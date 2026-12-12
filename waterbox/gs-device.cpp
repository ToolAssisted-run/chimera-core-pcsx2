/* A graphics device made of memory.
 *
 * PCSX2's software renderer draws the PS2's picture with the CPU, into the
 * emulated console's own video memory - which is exactly what a sandboxed core
 * wants. What it does NOT want is the last step: PCSX2 then hands that picture
 * to a GSDevice, meaning Direct3D, Vulkan, OpenGL or Metal, so a window can
 * show it. There is no window here, and no GPU.
 *
 * So this is a GSDevice whose textures are `std::vector<u8>` and whose drawing
 * operations are memcpy. It implements the handful of things the software path
 * actually asks for:
 *
 *   CreateSurface   a texture is width * height * 4 bytes of RGBA8
 *   Update / Map    the renderer writing its frame into one
 *   DoMerge         the PS2 has TWO display circuits; this is where they are
 *                   combined into the picture a television would show
 *   DoInterlace     and where a field is placed into that picture
 *   DoStretchRect   a scaled copy, point-sampled
 *   CopyRect        a copy
 *
 * and answers everything else - shaders, CAS, FXAA, GPU timing, windows,
 * fullscreen - the way a machine with no GPU should: not supported, nothing
 * done. The hardware renderer's entry point (RenderHW) is unreachable, because
 * patch 0002 leaves no hardware renderer in the build.
 *
 * The result is that GSDevice::GetCurrent() holds the finished frame in plain
 * memory after every vsync, which is what cinterface.cpp hands the frontend.
 *
 * Point sampling rather than bilinear is deliberate: it is what the console
 * does when it scans out, it is reproducible to the bit, and a movie that
 * replays on another machine must not depend on how someone's filter rounded.
 */
#include "GS/GS.h"
#ifdef CHIMERA_GUEST_GL
#include "GS/Renderers/OpenGL/GSTextureOGL.h"
#include "glad/gl.h"
#include <vector>
#endif
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Common/GSTexture.h"

#include "common/Console.h"

#include <algorithm>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>

#include <emulibc.h>

/* Set by the "verbose" setting (cinterface.cpp), which owns it because it must
 * live outside the savestate: a diagnostic switch is not machine state, and a
 * state saved with tracing off would otherwise turn it off again on load. */
extern "C" int chimera_gs_trace;

namespace
{
	/* ---------------------------------------------------------------------
	 * A texture: a size, a format, and the bytes.
	 */
	class ChimeraTexture final : public GSTexture
	{
	public:
		ChimeraTexture(Usage usage, int width, int height, int levels, Format format)
		{
			m_size = GSVector2i(width, height);
			m_mipmap_levels = std::max(levels, 1);
			m_usage = usage;
			m_format = format;
			m_pitch = width * BytesPerPixel(format);
			m_data.resize(static_cast<size_t>(m_pitch) * static_cast<size_t>(std::max(height, 1)));
		}

		static int BytesPerPixel(Format format)
		{
			switch (format)
			{
				case Format::UNorm8: return 1;
				case Format::UInt16: return 2;
				case Format::ColorHDR:
				case Format::ColorClip: return 8;
				default: return 4;
			}
		}

		void* GetNativeHandle() const override { return const_cast<u8*>(m_data.data()); }

		bool Update(const GSVector4i& r, const void* data, int pitch, int layer) override
		{
			if (layer != 0)
				return true;

			const int bpp = BytesPerPixel(m_format);
			const int rows = std::min(r.height(), m_size.y - r.y);
			const int bytes = std::min(r.width(), m_size.x - r.x) * bpp;
			if (rows <= 0 || bytes <= 0)
				return true;

			const u8* src = static_cast<const u8*>(data);
			u8* dst = m_data.data() + static_cast<size_t>(r.y) * m_pitch + static_cast<size_t>(r.x) * bpp;
			for (int y = 0; y < rows; y++, src += pitch, dst += m_pitch)
				std::memcpy(dst, src, bytes);

			m_state = State::Dirty;
			return true;
		}

		bool Map(GSMap& m, const GSVector4i* r, int layer) override
		{
			if (layer != 0)
				return false;

			const int bpp = BytesPerPixel(m_format);
			const int x = r ? r->x : 0;
			const int y = r ? r->y : 0;
			m.bits = m_data.data() + static_cast<size_t>(y) * m_pitch + static_cast<size_t>(x) * bpp;
			m.pitch = m_pitch;
			m_state = State::Dirty;
			return true;
		}

		void Unmap() override {}
		void GenerateMipmap() override {}
#ifdef PCSX2_DEVBUILD
		void SetDebugName(std::string_view name) override {}
#endif

		int GetPitch() const { return m_pitch; }
		u8* GetBits() { return m_data.data(); }
		const u8* GetBits() const { return m_data.data(); }

	private:
		int m_pitch = 0;
		std::vector<u8> m_data;
	};

	/* The core's "verbose" setting, or CHIMERA_GS_TRACE in the environment,
	 * says how a frame is assembled: the machine's display mode, which
	 * deinterlacer that led to, which display circuits are on, and where each
	 * lands in the picture. The setting exists because a sandboxed guest cannot
	 * read the environment - and the environment stays because the native
	 * reference build is not sandboxed. It is how EX3's every-other-row ghost
	 * was traced to a deinterlacer running on a game that draws whole frames.
	 */
	bool ChimeraGSTrace()
	{
		return chimera_gs_trace != 0 || getenv("CHIMERA_GS_TRACE") != nullptr;
	}
}

/* The same switch, for the patched GSRenderer::Merge, which reports the
 * machine's own display mode and the deinterlacer it led to. */
extern "C" bool ChimeraGSTraceC() { return ChimeraGSTrace(); }

namespace
{

	/* A point-sampled scaled copy: the one drawing operation this device
	 * really performs. Everything else here is a special case of it.
	 */
	void BlitScaled(ChimeraTexture* src, const GSVector4& sRect, ChimeraTexture* dst, const GSVector4& dRect)
	{
		if (!src || !dst)
			return;

		const int bpp = ChimeraTexture::BytesPerPixel(dst->GetFormat());
		if (bpp != ChimeraTexture::BytesPerPixel(src->GetFormat()))
			return;

		/* The rects arrive normalised (0..1) from the shader-shaped API. */
		const GSVector2i ssize = src->GetSize();
		const GSVector2i dsize = dst->GetSize();
		const float su0 = sRect.x * static_cast<float>(ssize.x);
		const float sv0 = sRect.y * static_cast<float>(ssize.y);
		const float su1 = sRect.z * static_cast<float>(ssize.x);
		const float sv1 = sRect.w * static_cast<float>(ssize.y);

		const int dx0 = std::max(static_cast<int>(dRect.x), 0);
		const int dy0 = std::max(static_cast<int>(dRect.y), 0);
		const int dx1 = std::min(static_cast<int>(dRect.z), dsize.x);
		const int dy1 = std::min(static_cast<int>(dRect.w), dsize.y);
		if (dx1 <= dx0 || dy1 <= dy0)
			return;

		const float dw = dRect.z - dRect.x;
		const float dh = dRect.w - dRect.y;
		if (dw <= 0.0f || dh <= 0.0f)
			return;

		for (int dy = dy0; dy < dy1; dy++)
		{
			const float v = sv0 + (sv1 - sv0) * ((static_cast<float>(dy) + 0.5f - dRect.y) / dh);
			const int sy = std::clamp(static_cast<int>(v), 0, ssize.y - 1);
			const u8* srow = src->GetBits() + static_cast<size_t>(sy) * src->GetPitch();
			u8* drow = dst->GetBits() + static_cast<size_t>(dy) * dst->GetPitch();

			for (int dx = dx0; dx < dx1; dx++)
			{
				const float u = su0 + (su1 - su0) * ((static_cast<float>(dx) + 0.5f - dRect.x) / dw);
				const int sx = std::clamp(static_cast<int>(u), 0, ssize.x - 1);
				std::memcpy(drow + static_cast<size_t>(dx) * bpp, srow + static_cast<size_t>(sx) * bpp, bpp);
			}
		}
	}

	/* Reads one texel, clamped, as RGBA8. The interlace shaders are the only
	 * thing here that has to look at a pixel rather than copy it. */
	inline void ReadTexel(const ChimeraTexture* src, int x, int y, float out[4])
	{
		const GSVector2i size = src->GetSize();
		x = std::clamp(x, 0, size.x - 1);
		y = std::clamp(y, 0, size.y - 1);
		const u8* p = src->GetBits() + static_cast<size_t>(y) * src->GetPitch() + static_cast<size_t>(x) * 4;
		for (int i = 0; i < 4; i++) out[i] = static_cast<float>(p[i]);
	}

	/* A scaled copy that can sample bilinearly in Y and can write only the
	 * lines of one field.
	 *
	 * fieldParity >= 0 writes only destination lines whose low bit equals it
	 * and leaves the rest alone (the weave shader's `discard`); -1 writes every
	 * line. bilinear follows upstream's Filter argument, which is Nearest for
	 * weave and Bilinear for bob.
	 */
	void BlitFiltered(ChimeraTexture* src, const GSVector4& sRect, ChimeraTexture* dst,
		const GSVector4& dRect, bool bilinear, int fieldParity)
	{
		if (!src || !dst)
			return;
		if (ChimeraTexture::BytesPerPixel(src->GetFormat()) != 4
			|| ChimeraTexture::BytesPerPixel(dst->GetFormat()) != 4)
		{
			BlitScaled(src, sRect, dst, dRect);
			return;
		}

		const GSVector2i ssize = src->GetSize();
		const GSVector2i dsize = dst->GetSize();
		const float su0 = sRect.x * static_cast<float>(ssize.x);
		const float sv0 = sRect.y * static_cast<float>(ssize.y);
		const float su1 = sRect.z * static_cast<float>(ssize.x);
		const float sv1 = sRect.w * static_cast<float>(ssize.y);

		const int dx0 = std::max(static_cast<int>(dRect.x), 0);
		const int dy0 = std::max(static_cast<int>(dRect.y), 0);
		const int dx1 = std::min(static_cast<int>(dRect.z), dsize.x);
		const int dy1 = std::min(static_cast<int>(dRect.w), dsize.y);
		const float dw = dRect.z - dRect.x;
		const float dh = dRect.w - dRect.y;
		if (dx1 <= dx0 || dy1 <= dy0 || dw <= 0.0f || dh <= 0.0f)
			return;

		for (int dy = dy0; dy < dy1; dy++)
		{
			if (fieldParity >= 0 && (dy & 1) != fieldParity)
				continue;   /* discard: this line belongs to the other field */

			const float v = sv0 + (sv1 - sv0) * ((static_cast<float>(dy) + 0.5f - dRect.y) / dh) - 0.5f;
			u8* drow = dst->GetBits() + static_cast<size_t>(dy) * dst->GetPitch();

			for (int dx = dx0; dx < dx1; dx++)
			{
				const float u = su0 + (su1 - su0) * ((static_cast<float>(dx) + 0.5f - dRect.x) / dw) - 0.5f;
				float rgba[4];
				if (bilinear)
				{
					const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
					const float fx = u - static_cast<float>(x0), fy = v - static_cast<float>(y0);
					float c00[4], c10[4], c01[4], c11[4];
					ReadTexel(src, x0, y0, c00);
					ReadTexel(src, x0 + 1, y0, c10);
					ReadTexel(src, x0, y0 + 1, c01);
					ReadTexel(src, x0 + 1, y0 + 1, c11);
					for (int i = 0; i < 4; i++)
					{
						const float top = c00[i] + (c10[i] - c00[i]) * fx;
						const float bot = c01[i] + (c11[i] - c01[i]) * fx;
						rgba[i] = top + (bot - top) * fy;
					}
				}
				else
				{
					ReadTexel(src, static_cast<int>(std::floor(u + 0.5f)), static_cast<int>(std::floor(v + 0.5f)), rgba);
				}

				for (int i = 0; i < 4; i++)
					drow[static_cast<size_t>(dx) * 4 + i] = static_cast<u8>(std::clamp(rgba[i] + 0.5f, 0.0f, 255.0f));
			}
		}
	}

	/* ps_main3: the MAD buffer.
	 *
	 * The motion-adaptive deinterlacer needs to remember fields. Its memory is
	 * a texture twice the height of the picture, holding two BANKS of two
	 * interleaved fields each; this pass writes the current field into the bank
	 * the caller names, at the lines whose parity matches. Everything else in
	 * the bank is left alone, which is how the older fields survive.
	 */
	void BlitMadBuffer(ChimeraTexture* src, const GSVector4& sRect, ChimeraTexture* dst,
		const GSVector4& dRect, const InterlaceConstantBuffer& cb)
	{
		if (!src || !dst)
			return;

		const int idx = static_cast<int>(cb.ZrH.x);
		const int bank = idx >> 1;
		const int field = idx & 1;
		/* The source's height, and the line alignment an odd one needs so that
		 * bank 1 does not start on the wrong parity (upstream's lofs). */
		const int vres = static_cast<int>(cb.ZrH.z) >> 1;
		const int lofs = ((((vres + 1) >> 1) << 1) - vres) & bank;

		const GSVector2i ssize = src->GetSize();
		const GSVector2i dsize = dst->GetSize();
		const float sv0 = sRect.y * static_cast<float>(ssize.y);
		const float sv1 = sRect.w * static_cast<float>(ssize.y);
		const float su0 = sRect.x * static_cast<float>(ssize.x);
		const float su1 = sRect.z * static_cast<float>(ssize.x);

		const int dx0 = std::max(static_cast<int>(dRect.x), 0);
		const int dy0 = std::max(static_cast<int>(dRect.y), 0);
		const int dx1 = std::min(static_cast<int>(dRect.z), dsize.x);
		const int dy1 = std::min(static_cast<int>(dRect.w), dsize.y);
		const float dw = dRect.z - dRect.x;
		const float dh = dRect.w - dRect.y;
		if (dx1 <= dx0 || dy1 <= dy0 || dw <= 0.0f || dh <= 0.0f)
			return;

		for (int dy = dy0; dy < dy1; dy++)
		{
			if (((dy + lofs) & 1) != field)
				continue;   /* discard: this line belongs to the other field */

			const float v = sv0 + (sv1 - sv0) * ((static_cast<float>(dy) + 0.5f - dRect.y) / dh);
			const int sy = std::clamp(static_cast<int>(v), 0, ssize.y - 1);
			const u8* srow = src->GetBits() + static_cast<size_t>(sy) * src->GetPitch();
			u8* drow = dst->GetBits() + static_cast<size_t>(dy) * dst->GetPitch();

			for (int dx = dx0; dx < dx1; dx++)
			{
				const float u = su0 + (su1 - su0) * ((static_cast<float>(dx) + 0.5f - dRect.x) / dw);
				const int sx = std::clamp(static_cast<int>(u), 0, ssize.x - 1);
				std::memcpy(drow + static_cast<size_t>(dx) * 4, srow + static_cast<size_t>(sx) * 4, 4);
			}
		}
	}

	/* ps_main4: the MAD reconstruction.
	 *
	 * For every line the current field does not have, decide between weaving
	 * the line the previous field left there and inventing one from the lines
	 * above and below - by asking whether anything MOVED between the two banks.
	 * Still picture: weave, and the full vertical detail survives. Motion:
	 * interpolate, and nothing combs.
	 *
	 * The arithmetic is upstream's, in 0..255 rather than 0..1, so the
	 * sensitivity is scaled once and everything else follows.
	 */
	void BlitMadReconstruct(ChimeraTexture* src, const GSVector4& sRect, ChimeraTexture* dst,
		const GSVector4& dRect, const InterlaceConstantBuffer& cb)
	{
		if (!src || !dst)
			return;

		const int idx = static_cast<int>(cb.ZrH.x);
		const int field = idx & 1;
		const float thr = cb.ZrH.w * 255.0f;

		const GSVector2i ssize = src->GetSize();
		const GSVector2i dsize = dst->GetSize();
		const int dx0 = std::max(static_cast<int>(dRect.x), 0);
		const int dy0 = std::max(static_cast<int>(dRect.y), 0);
		const int dx1 = std::min(static_cast<int>(dRect.z), dsize.x);
		const int dy1 = std::min(static_cast<int>(dRect.w), dsize.y);
		if (dx1 <= dx0 || dy1 <= dy0)
			return;

		/* The banks, as a row offset into the source: bank 1 is the lower half.
		 * upstream's bofs = (0, 0.5) over a texture of twice the height. */
		const int bofs = ssize.y / 2;

		/* Which bank each of the four samples comes from (upstream's switch on
		 * idx): t0/t1 are the newer pair, t2/t3 the older. */
		int o0, o1, o2, o3;
		switch (idx)
		{
			case 1:  o0 = 0;    o1 = 0;    o2 = bofs; o3 = bofs; break;
			case 2:  o0 = bofs; o1 = 0;    o2 = 0;    o3 = bofs; break;
			case 3:  o0 = bofs; o1 = bofs; o2 = 0;    o3 = 0;    break;
			default: o0 = 0;    o1 = bofs; o2 = bofs; o3 = 0;    break;
		}

		const int lastLine = dsize.y - 1;

		for (int dy = dy0; dy < dy1; dy++)
		{
			u8* drow = dst->GetBits() + static_cast<size_t>(dy) * dst->GetPitch();
			const bool haveIt = (dy & 1) == field;
			/* The first and last lines have no pair to interpolate from, so
			 * they are always weaved (upstream's iptr.y bounds test). */
			const bool edge = (dy <= 0) || (dy >= lastLine);

			for (int dx = dx0; dx < dx1; dx++)
			{
				float out[4];
				if (haveIt)
				{
					ReadTexel(src, dx, dy + o0, out);
				}
				else
				{
					float cn[4];
					ReadTexel(src, dx, dy + o1, cn);
					if (edge)
					{
						for (int i = 0; i < 4; i++) out[i] = cn[i];
					}
					else
					{
						float hn[4], ln[4], ho[4], co[4], lo[4];
						ReadTexel(src, dx, dy - 1 + o0, hn);
						ReadTexel(src, dx, dy + 1 + o0, ln);
						ReadTexel(src, dx, dy - 1 + o2, ho);
						ReadTexel(src, dx, dy + o3, co);
						ReadTexel(src, dx, dy + 1 + o2, lo);

						/* How much each of the three lines moved between the
						 * two banks, as the largest of its colour channels. */
						auto motion = [thr](const float a[4], const float b[4]) {
							float m = -thr;
							for (int i = 0; i < 3; i++)
							{
								const float d = std::fabs(a[i] - b[i]) - thr;
								if (d > m) m = d;
							}
							return m;
						};
						const float mh = motion(hn, ho);
						const float mc = motion(cn, co);
						const float ml = motion(ln, lo);

						bool interpolate;
						if (mh > 0.0f || ml > 0.0f || mc > 0.0f)
						{
							interpolate = true;   /* moving: invent the line */
						}
						else if (mh != -thr || ml != -thr || mc != -thr)
						{
							/* Nearly still. If this field's own line differs
							 * from its neighbours by more than they differ
							 * from each other, it is probably not this line. */
							const float mhln = motion(hn, ln);
							const float mchn = motion(hn, cn);
							interpolate = (mhln < 0.0f && mchn >= mhln * 0.90f);
						}
						else
						{
							interpolate = false;  /* perfectly still: weave */
						}

						for (int i = 0; i < 4; i++)
							out[i] = interpolate ? (hn[i] + ln[i]) * 0.5f : cn[i];
					}
				}

				for (int i = 0; i < 4; i++)
					drow[static_cast<size_t>(dx) * 4 + i] = static_cast<u8>(std::clamp(out[i] + 0.5f, 0.0f, 255.0f));
			}
		}
	}

	/* ps_main2: each output line is the weighted average of itself and the two
	 * lines around it, which is what softens a woven frame's combing. */
	void BlitBlend(ChimeraTexture* src, const GSVector4& sRect, ChimeraTexture* dst, const GSVector4& dRect)
	{
		if (!src || !dst)
			return;
		if (ChimeraTexture::BytesPerPixel(src->GetFormat()) != 4
			|| ChimeraTexture::BytesPerPixel(dst->GetFormat()) != 4)
		{
			BlitScaled(src, sRect, dst, dRect);
			return;
		}

		const GSVector2i ssize = src->GetSize();
		const GSVector2i dsize = dst->GetSize();
		const float su0 = sRect.x * static_cast<float>(ssize.x);
		const float sv0 = sRect.y * static_cast<float>(ssize.y);
		const float su1 = sRect.z * static_cast<float>(ssize.x);
		const float sv1 = sRect.w * static_cast<float>(ssize.y);

		const int dx0 = std::max(static_cast<int>(dRect.x), 0);
		const int dy0 = std::max(static_cast<int>(dRect.y), 0);
		const int dx1 = std::min(static_cast<int>(dRect.z), dsize.x);
		const int dy1 = std::min(static_cast<int>(dRect.w), dsize.y);
		const float dw = dRect.z - dRect.x;
		const float dh = dRect.w - dRect.y;
		if (dx1 <= dx0 || dy1 <= dy0 || dw <= 0.0f || dh <= 0.0f)
			return;

		for (int dy = dy0; dy < dy1; dy++)
		{
			const float v = sv0 + (sv1 - sv0) * ((static_cast<float>(dy) + 0.5f - dRect.y) / dh) - 0.5f;
			const int sy = static_cast<int>(std::floor(v + 0.5f));
			u8* drow = dst->GetBits() + static_cast<size_t>(dy) * dst->GetPitch();

			for (int dx = dx0; dx < dx1; dx++)
			{
				const float u = su0 + (su1 - su0) * ((static_cast<float>(dx) + 0.5f - dRect.x) / dw) - 0.5f;
				const int sx = static_cast<int>(std::floor(u + 0.5f));
				float c0[4], c1[4], c2[4];
				ReadTexel(src, sx, sy - 1, c0);
				ReadTexel(src, sx, sy, c1);
				ReadTexel(src, sx, sy + 1, c2);
				for (int i = 0; i < 4; i++)
				{
					const float blended = (c0[i] + c1[i] * 2.0f + c2[i]) * 0.25f;
					drow[static_cast<size_t>(dx) * 4 + i] = static_cast<u8>(std::clamp(blended + 0.5f, 0.0f, 255.0f));
				}
			}
		}
	}

	/* ---------------------------------------------------------------------
	 * The device.
	 */
	class ChimeraDevice final : public GSDevice
	{
	public:
		ChimeraDevice()
		{
			m_max_texture_size = 4096;
			m_features.texture_barrier = false;
			m_features.broken_point_sampler = false;
			m_features.primitive_id = false;
			m_features.prefer_new_textures = false;
			m_features.dxt_textures = false;
			m_features.bptc_textures = false;
			m_features.framebuffer_fetch = false;
			m_features.stencil_buffer = false;
			m_features.cas_sharpening = false;
			m_features.test_and_sample_depth = false;
		}

		RenderAPI GetRenderAPI() const override { return RenderAPI::None; }
		bool HasSurface() const override { return true; }
		void DestroySurface() override {}
		bool UpdateWindow() override { return true; }
		void ResizeWindow(u32 width, u32 height, float scale) override {}
		bool SupportsExclusiveFullscreen() const override { return false; }

		/* There is no window to present into: the frontend takes the finished
		 * picture out of GetCurrent() instead. Saying "occluded" here would
		 * make the GS skip work; saying OK and then drawing nothing is what a
		 * device with no screen honestly does.
		 */
		PresentResult BeginPresent(bool frame_skip) override { return PresentResult::FrameSkipped; }
		void EndPresent() override {}
		void SetVSyncMode(GSVSyncMode mode, bool allow_present_throttle) override {}

		std::string GetDriverInfo() const override { return "Chimera software device"; }
		bool SetGPUTimingEnabled(bool enabled) override { return false; }
		float GetAndResetAccumulatedGPUTime() override { return 0.0f; }
		bool SetGPUPipelineStatisticsEnabled(bool enabled) override { return false; }
		GPUPipelineStatistics GetAndResetAccumulatedGPUPipelineStatistics() override { return {}; }

		void PushDebugGroup(const char* fmt, ...) override {}
		void PopDebugGroup() override {}
		void InsertDebugMessage(DebugMessageCategory category, const char* fmt, ...) override {}

		std::unique_ptr<GSDownloadTexture> CreateDownloadTexture(u32 width, u32 height,
			GSTexture::Format format) override
		{
			return nullptr;
		}

		void CopyRect(GSTexture* sTex, GSTexture* dTex, const GSVector4i& r, u32 destX, u32 destY) override
		{
			ChimeraTexture* src = static_cast<ChimeraTexture*>(sTex);
			ChimeraTexture* dst = static_cast<ChimeraTexture*>(dTex);
			if (!src || !dst)
				return;

			const int bpp = ChimeraTexture::BytesPerPixel(dst->GetFormat());
			const int rows = std::min(r.height(), dst->GetSize().y - static_cast<int>(destY));
			const int cols = std::min(r.width(), dst->GetSize().x - static_cast<int>(destX));
			for (int y = 0; y < rows; y++)
			{
				std::memcpy(dst->GetBits() + static_cast<size_t>(destY + y) * dst->GetPitch() + static_cast<size_t>(destX) * bpp,
					src->GetBits() + static_cast<size_t>(r.y + y) * src->GetPitch() + static_cast<size_t>(r.x) * bpp,
					static_cast<size_t>(cols) * bpp);
			}
		}

		void PresentRect(GSTexture* sTex, const GSVector4& sRect, GSTexture* dTex, const GSVector4& dRect,
			PresentShader shader, float shaderTime, Filter filter) override
		{
			BlitScaled(static_cast<ChimeraTexture*>(sTex), sRect, static_cast<ChimeraTexture*>(dTex), dRect);
		}

		void UpdateCLUTTexture(GSTexture* sTex, float sScale, u32 offsetX, u32 offsetY, GSTexture* dTex,
			u32 dOffset, u32 dSize) override {}
		void ConvertToIndexedTexture(GSTexture* sTex, float sScale, u32 offsetX, u32 offsetY, u32 SBW, u32 SPSM,
			GSTexture* dTex, u32 DBW, u32 DPSM) override {}
		void FilteredDownsampleTexture(GSTexture* sTex, GSTexture* dTex, u32 downsample_factor,
			const GSVector2i& clamp_min, const GSVector4& dRect) override {}

		/* Unreachable: patch 0002 leaves no hardware renderer to call it. */
		void RenderHW(GSHWDrawConfig& config) override {}
		void ClearSamplerCache() override {}

	protected:
		GSTexture* CreateSurface(GSTexture::Usage usage, int width, int height, int levels,
			GSTexture::Format format) override
		{
			return new ChimeraTexture(usage, width, height, levels, format);
		}

		/* The two display circuits, combined. PMODE says which are enabled and
		 * how they blend; the software path gives us each already in RGBA8, so
		 * a copy of the enabled ones in order is the picture.
		 */
		void DoMerge(GSTexture* sTex[3], GSVector4* sRect, GSTexture* dTex, GSVector4* dRect,
			const GSRegPMODE& PMODE, const GSRegEXTBUF& EXTBUF, u32 c, const Filter filter) override
		{
			ChimeraTexture* dst = static_cast<ChimeraTexture*>(dTex);
			if (!dst)
				return;

			if (ChimeraGSTrace())
			{
				fprintf(stderr, "merge: dst %dx%d EN1=%d EN2=%d\n", dst->GetSize().x, dst->GetSize().y, PMODE.EN1, PMODE.EN2);
				for (int i = 0; i < 2; i++)
				{
					if (!sTex[i]) { fprintf(stderr, "  [%d] none\n", i); continue; }
					fprintf(stderr, "  [%d] src %dx%d sRect %.3f %.3f %.3f %.3f dRect %.1f %.1f %.1f %.1f\n", i,
						sTex[i]->GetSize().x, sTex[i]->GetSize().y,
						sRect[i].x, sRect[i].y, sRect[i].z, sRect[i].w,
						dRect[i].x, dRect[i].y, dRect[i].z, dRect[i].w);
				}
			}

			/* The background the circuits are drawn over. */
			std::memset(dst->GetBits(), 0, static_cast<size_t>(dst->GetPitch()) * dst->GetSize().y);

			if (sTex[1] && PMODE.EN2)
				BlitScaled(static_cast<ChimeraTexture*>(sTex[1]), sRect[1], dst, dRect[1]);
			if (sTex[0] && PMODE.EN1)
				BlitScaled(static_cast<ChimeraTexture*>(sTex[0]), sRect[0], dst, dRect[0]);
		}

		/* A field placed into the frame.
		 *
		 * These ARE the deinterlacers, and they have to be the same ones the
		 * hardware renderer runs or a project would draw two different pictures
		 * depending on which renderer it chose. They are ports of
		 * bin/resources/shaders/opengl/interlace.glsl, ps_main0..4, kept in the
		 * same order and with the same arithmetic.
		 *
		 * The motion-adaptive pair (ps_main3/4) IS here, and the reason it can
		 * be is this device: its textures are the guest's own memory, so the
		 * three fields of history the deinterlacer remembers are inside the
		 * savestate like everything else. On a GPU they would not be, which is
		 * why upstream's own docs treat that history as the renderer's. See
		 * waterbox.config's "deinterlace" setting.
		 */
		void DoInterlace(GSTexture* sTex, const GSVector4& sRect, GSTexture* dTex, const GSVector4& dRect,
			ShaderInterlace shader, Filter filter, const InterlaceConstantBuffer& cb) override
		{
			if (ChimeraGSTrace())
				fprintf(stderr, "interlace: shader=%d src %dx%d sRect %.3f %.3f %.3f %.3f dRect %.1f %.1f %.1f %.1f field=%d\n",
					(int)shader, sTex ? sTex->GetSize().x : 0, sTex ? sTex->GetSize().y : 0,
					sRect.x, sRect.y, sRect.z, sRect.w, dRect.x, dRect.y, dRect.z, dRect.w,
					(int)cb.ZrH.x & 1);

			ChimeraTexture* src = static_cast<ChimeraTexture*>(sTex);
			ChimeraTexture* dst = static_cast<ChimeraTexture*>(dTex);
			if (!src || !dst)
				return;

			switch (shader)
			{
				case ShaderInterlace::WEAVE:
					/* ps_main0: only the destination lines whose parity matches
					 * this field are written. The others keep what the previous
					 * field left there, which is what weaves the two together -
					 * and which is also the history a savestate does not hold. */
					BlitFiltered(src, sRect, dst, dRect, false, static_cast<int>(cb.ZrH.x) & 1);
					return;

				case ShaderInterlace::BOB:
					/* ps_main1: the whole field, scaled. Bilinear, because that
					 * is what upstream asks for here and half the lines of the
					 * picture are being invented either way. */
					BlitFiltered(src, sRect, dst, dRect, true, -1);
					return;

				case ShaderInterlace::BLEND:
					/* ps_main2: (line above + 2*line + line below) / 4. */
					BlitBlend(src, sRect, dst, dRect);
					return;

				case ShaderInterlace::MAD_BUFFER:
					/* ps_main3: the current field into one of the two banks. */
					BlitMadBuffer(src, sRect, dst, dRect, cb);
					return;

				case ShaderInterlace::MAD_RECONSTRUCT:
					/* ps_main4: weave where nothing moved, interpolate where
					 * something did. */
					BlitMadReconstruct(src, sRect, dst, dRect, cb);
					return;

				default:
					BlitScaled(src, sRect, dst, dRect);
					return;
			}
		}

		void DoFXAA(GSTexture* sTex, GSTexture* dTex) override {}
		void DoShadeBoost(GSTexture* sTex, GSTexture* dTex, const float params[4]) override {}
		bool DoCAS(GSTexture* sTex, GSTexture* dTex, bool sharpen_only,
			const std::array<u32, NUM_CAS_CONSTANTS>& constants) override
		{
			return false;
		}

		void DoStretchRect(GSTexture* sTex, const GSVector4& sRect, GSTexture* dTex, const GSVector4& dRect,
			ShaderConvertSelector shader, Filter filter) override
		{
			BlitScaled(static_cast<ChimeraTexture*>(sTex), sRect, static_cast<ChimeraTexture*>(dTex), dRect);
		}
	};
} // namespace

std::unique_ptr<GSDevice> MakeChimeraGSDevice()
{
	return std::make_unique<ChimeraDevice>();
}

/* Where an OpenGL frame is read back to. Not a heap vector: that is part of
 * every savestate, and at 4x internal resolution a frame is 18 MB. It is
 * invisible memory, and so is the pointer to it.
 *
 * It is taken DURING INIT (ChimeraGSReserveFrame) and never later. What a
 * state load leaves alone in the invisible heap is the CONTENTS of its pages.
 * Whether a page is mapped at all is part of every state, and so is the
 * allocator's own cursor (emulibc's __invisible_current is ordinary data). So
 * memory taken on first use - which is what this did - was unmapped again by
 * loading any state made before that first use, the frame-0 anchor to begin
 * with, while this pointer, being invisible, went on pointing at it. The next
 * read-back was the GPU driver writing through it into nothing, in host code,
 * which is the end of the process and not of the machine (chimera issue #217:
 * going back to the start of a run under the hardware renderer). And a state
 * loaded by a new process before its first frame carried the cursor past the
 * memory the last process took, so every reopening took 20 MB more of a 64 MB
 * heap. Taken before the first state exists, the mapping and the cursor are
 * the same in every state there will ever be. */
static constexpr int kFrameMaxW = 2560, kFrameMaxH = 2048;
ECL_INVISIBLE static u8* g_frameBack;
/* The size of the frame last read back into g_frameBack; 0 when none was.
 * And whether this frame's is still to be read, when Chimera asks for it
 * (ChimeraGSReadFrame says which). Invisible with the pixels they describe. */
ECL_INVISIBLE static int g_frameBackW, g_frameBackH;
ECL_INVISIBLE static bool g_frameOnDemand;

#ifdef CHIMERA_GUEST_GL
/* A texture of the Vulkan device, read back: PCSX2's own download texture,
 * one kept for each format and as large as the largest asked for so far. The
 * rows it returns are good until the next call. Used for the finished frame
 * (below) and for the render targets a state carries (gs-shadow.cpp).
 *
 * They belong to the device, so they are dropped before it is - after a load,
 * while the old device is being let go of (ChimeraGSDropDownloads). */
static std::unique_ptr<GSDownloadTexture> s_downloads[static_cast<int>(GSTexture::Format::Last) + 1];

const u8* ChimeraGSDownload(GSTexture* tex, int width, int height, u32* pitch)
{
	std::unique_ptr<GSDownloadTexture>& dl = s_downloads[static_cast<int>(tex->GetFormat())];
	if (!dl || static_cast<int>(dl->GetWidth()) < width || static_cast<int>(dl->GetHeight()) < height)
	{
		const u32 w = std::max<u32>(width, dl ? dl->GetWidth() : 0);
		const u32 h = std::max<u32>(height, dl ? dl->GetHeight() : 0);
		dl.reset();
		dl = g_gs_device->CreateDownloadTexture(w, h, tex->GetFormat());
		if (!dl)
			return nullptr;
	}
	const GSVector4i rc(0, 0, width, height);
	dl->CopyFromTexture(rc, tex, rc, 0, true);
	dl->Flush();
	if (!dl->Map(rc))
		return nullptr;
	*pitch = dl->GetMapPitch();
	return dl->GetMapPointer();
}

void ChimeraGSDropDownloads()
{
	for (std::unique_ptr<GSDownloadTexture>& dl : s_downloads)
		dl.reset();
}
#endif

extern "C" void ChimeraGSReserveFrame()
{
	if (!g_frameBack)
		g_frameBack = static_cast<u8*>(alloc_invisible((size_t)kFrameMaxW * kFrameMaxH * 4));
}

#ifdef CHIMERA_GUEST_GL
extern "C" bool chimera_gl_bridged();

static bool ChimeraGSOnACard()
{
	const RenderAPI api = g_gs_device->GetRenderAPI();
	return api == RenderAPI::OpenGL || api == RenderAPI::Vulkan;
}

/* Whether reading this frame back changes the core's own memory. Under
 * Vulkan it does: PCSX2's download texture, the command buffer it submits and
 * the mapped copy are all in it. Under the guest's own softpipe ("opengl", or
 * "opengl-hw" with no GPU offered) it does: Mesa is in it, and allocates for
 * glGetTextureImage. Through the GL bridge only the pixels cross, into
 * invisible memory - unless the frame is larger than g_frameBack, when the
 * smaller target it is shrunk into comes from the device's pool. */
static bool ChimeraGSReadbackTouchesMemory(GSTexture* current)
{
	if (g_gs_device->GetRenderAPI() == RenderAPI::Vulkan || !chimera_gl_bridged())
		return true;
	const GSVector2i size = current->GetSize();
	return size.x > kFrameMaxW || size.y > kFrameMaxH;
}

/* The finished frame of a renderer that draws on a card, read back into
 * g_frameBack. An OpenGL frame larger than the frontend's buffer (a
 * high-resolution mode at 3x or 4x) is shrunk to fit on the GPU first -
 * PCSX2's own StretchRect into a smaller target, point sampled like
 * everything else here - and that is what is read back. */
static void ChimeraGSReadBack(GSTexture* current)
{
	g_frameBackW = g_frameBackH = 0;
	const RenderAPI api = g_gs_device->GetRenderAPI();
	{
		/* never taken here: see g_frameBack */
		if (!g_frameBack)
			return;
		GSVector2i size = current->GetSize();
		if (size.x <= 0 || size.y <= 0)
			return;

		GSTexture* frame = current;
		GSTexture* fitted = nullptr;
		if (size.x > kFrameMaxW || size.y > kFrameMaxH)
		{
			const int step = std::max((size.x + kFrameMaxW - 1) / kFrameMaxW, (size.y + kFrameMaxH - 1) / kFrameMaxH);
			const GSVector2i out(size.x / step, size.y / step);
			fitted = g_gs_device->CreateRenderTarget(out, GSTexture::Format::Color, false);
			if (!fitted)
				return;
			g_gs_device->StretchRect(current, fitted, GSVector4(0.0f, 0.0f, (float)out.x, (float)out.y),
				ShaderConvert::COPY, Filter::Nearest);
			frame = fitted;
			size = out;
		}

		if (api == RenderAPI::Vulkan)
		{
			/* Under the Vulkan renderer the frame is an image on the card, and
			 * it comes back the way PCSX2 itself reads a texture back: its
			 * download texture, mapped, and the rows copied out of it. */
			u32 row_pitch = 0;
			const u8* const rows = ChimeraGSDownload(frame, size.x, size.y, &row_pitch);
			if (rows)
			{
				for (int y = 0; y < size.y; y++)
					std::memcpy(g_frameBack + (size_t)y * size.x * 4, rows + (size_t)y * row_pitch, (size_t)size.x * 4);
			}
			if (fitted)
				g_gs_device->Recycle(fitted);
			if (!rows)
				return;
		}
		else
		{
		/* glGetTextureImage rather than a framebuffer read: what was
		 * presented is this texture, and whatever is in framebuffer 0 is
		 * whatever was left lying there. */
		glGetTextureImage(static_cast<GSTextureOGL*>(frame)->GetID(), 0, GL_RGBA, GL_UNSIGNED_BYTE,
			(GLsizei)((size_t)size.x * size.y * 4), g_frameBack);
		if (fitted)
			g_gs_device->Recycle(fitted);
		}
		g_frameBackW = size.x;
		g_frameBackH = size.y;
	}
}

/* At the end of every frame, shown or not (cinterface.cpp, FrameAdvance). A
 * readback that changes the core's memory is done here, on every frame: it
 * used to be done only when Chimera asked for the picture, so a state stored
 * after frames run in a Turbo seek, which asks for none, held other bytes
 * than one stored after the same frames drawn (about 170 KB of heap under
 * Vulkan and under the softpipe), and Chimera's turbo states check failed.
 * This follows the owner's choice for the cores that draw on the card
 * (2026-12-11, "always draw"): the work is done on every frame, and only the
 * copy out (GetVideoBgra's conversion to BGRA) is skipped. A readback that
 * changes nothing (the GL bridge's, at a size that fits) is still left to the
 * frames shown: on a GTX 1060 it is a millisecond a frame, a sixth of a
 * Turbo seek's time (docs/PLAN.md, 2026-09-11). */
extern "C" void ChimeraGSReadFrame()
{
	g_frameBackW = g_frameBackH = 0;
	g_frameOnDemand = false;
	GSTexture* current = g_gs_device ? g_gs_device->GetCurrent() : nullptr;
	if (!current || !ChimeraGSOnACard())
		return;
	if (ChimeraGSReadbackTouchesMemory(current))
		ChimeraGSReadBack(current);
	else
		g_frameOnDemand = true;
}
#else
extern "C" void ChimeraGSReadFrame() {}
#endif

/* The finished frame, for cinterface.cpp: the bytes of whatever the GS last
 * presented, or nothing if it has not presented yet. On a card, the frame
 * ChimeraGSReadFrame read back at the end of the frame, or left to be read
 * now. */
extern "C" bool ChimeraGSGetFrame(const u8** bits, int* pitch, int* width, int* height)
{
	GSTexture* current = g_gs_device ? g_gs_device->GetCurrent() : nullptr;
	if (!current)
		return false;

#ifdef CHIMERA_GUEST_GL
	if (ChimeraGSOnACard())
	{
		if (g_frameOnDemand)
		{
			g_frameOnDemand = false;
			ChimeraGSReadBack(current);
		}
		if (!g_frameBack || g_frameBackW <= 0 || g_frameBackH <= 0)
			return false;
		*bits = g_frameBack;
		*pitch = g_frameBackW * 4;
		*width = g_frameBackW;
		*height = g_frameBackH;
		return true;
	}
#endif

	ChimeraTexture* tex = static_cast<ChimeraTexture*>(current);
	*bits = tex->GetBits();
	*pitch = tex->GetPitch();
	*width = tex->GetSize().x;
	*height = tex->GetSize().y;
	return true;
}
