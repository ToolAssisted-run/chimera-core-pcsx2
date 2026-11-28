# chimera-core-pcsx2: PCSX2 in miniBox's sandbox, as a Chimera core.
#
#   guest (core.wbx)   sh waterbox/setup-guest.sh
#                      ninja -C build/meson-guest core.wbx
#   native reference   meson setup build/meson-native
#                      ninja -C build/meson-native
#
# Both flavors compile the SAME curated source set (waterbox/sources.sh) with
# the SAME defines, and the equivalence gate compares them frame for frame.
# No GPU backend is built: a sandbox has none, and M1 draws nothing at all
# (see docs/PLAN.md - the renderer is its own milestone).
project('chimera-core-pcsx2', 'c', 'cpp',
  default_options: ['c_std=gnu11', 'cpp_std=c++20',
                    'optimization=2', 'debug=false', 'warning_level=0'])

fc = 'extern/pcsx2'
fc_abs = meson.current_source_dir() / fc
sh = find_program('sh')

# the submodule pin is pristine upstream; overlay the chimera patch set
# (idempotent - see docs/PLAN.md)
run_command(files('waterbox/apply-patches.sh'), check: true)

mb = get_option('minibox_dir')
if mb == ''
  mb_candidate = meson.current_source_dir() / '../chimera/extern/chimera-common-minibox'
  if import('fs').is_dir(mb_candidate)
    mb = mb_candidate
  else
    error('pass -Dminibox_dir=<miniBox checkout> (or keep one at ../chimera/extern/chimera-common-minibox)')
  endif
endif

# CHIMERA_WATERBOX marks the places upstream asks the host for something a
# sandbox does not have. NO_ASAN/NDEBUG are upstream's own; LIBRETRO is NOT
# set: this core drives Emulator directly rather than through the libretro
# shell, which exists to serve a GUI this core does not have.
defs = [
  '-DNDEBUG',
  # zlib's gz* sources call read/write/lseek and include <unistd.h> only when
  # this is set - ./configure would have set it, and nobody configured this
  # vendored copy. gcc 14 makes an implicit declaration an error, so without
  # it the NATIVE reference stopped building (the guest's musl headers
  # declare them anyway, which is why only one flavour noticed).
  '-DHAVE_UNISTD_H',
  '-DPCSX2_CORE',
  '-DCHIMERA_WATERBOX',
  # The software renderer generates its scanline routines at runtime through
  # xbyak. A sandbox would rather not host a code generator, and does not have
  # to: GSDrawScanline::CDrawScanline is the C++ path this build takes.
  # -Djit_rasterizer=true takes the other one, for a NATIVE reference that says
  # whether the two agree (they must; run-gate.sh's rasteriser leg checks it).
  '-DCHIMERA_SOFTWARE_ONLY', '-DCHIMERA_NO_INPUT_SOURCES', '-DCHIMERA_NO_GS_THREAD', '-DCHIMERA_NO_SHARED_MEMORY', '-DCHIMERA_FLAT_FILESYSTEM', '-DCHIMERA_MEMCARD_IN_MEMORY', '-DCHIMERA_NVRAM_IN_MEMORY', '-DCHIMERA_LAG_DETECTION',
  # The NAMCO System 246/256 boards: this package is a PlayStation 2 and the
  # three arcade machines Sony and NAMCO built out of one (waterbox/arcade/).
  # The define is what upstream's handful of hook sites are behind; which machine a
  # session is comes from the project, at runtime.
  '-DCHIMERA_ARCADE',
  # zstd ships hand-written amd64 assembly for one decode loop. The C path is
  # the same bytes out and one source language fewer in a cross-built guest.
  '-DZSTD_DISABLE_ASM',
  # What both flavors agree on, whichever C library is underneath.
  '-include', 'chimera-shim.h',
  '-Wno-deprecated-declarations',
  '-Wno-unused-variable',
  # PCSX2 is written for a compiler that lets any pointer reach any memory,
  # and its own build says so (pcsx2/CMakeLists.txt). Without this GCC may
  # drop a store made through the wrong type: a 16-bit write to a hardware
  # register is merged into a u32 through a u16 pointer (_hwWrite16), and the
  # register got the old word back. Klonoa 2 sets VIF1's TTE that way, and
  # without it its first movie frame stalled VIF1 for good.
  '-fno-strict-aliasing',
  # What PCSX2's build system passes the GNU demangler, whose headers otherwise
  # redeclare basename() and collide with the C library's.
  '-DHAVE_DECL_BASENAME=1', '-DHAVE_LIMITS_H=1', '-DHAVE_STDLIB_H=1',
  '-DHAVE_STRING_H=1',

]

# The CPU both flavors are built for, which is the CPU they run on: the guest
# is miniBox's machine for this host's CPU, and the native reference is the
# same sources for the same CPU. waterbox/sources.sh is told it too.
cpu = host_machine.cpu_family()
if cpu == 'x86_64'
  defs += [
    # PCSX2 refuses to compile below SSE 4.1, and the emulation itself uses
    # those instructions: both flavors get the same ones, so both compute the
    # same way.
    '-msse4.1',
    # What PCSX2's build system sets to say which machine it is compiling FOR.
    # Without it the processor-feature struct loses its members and the
    # emitter's headers stop making sense.
    '-D_M_X86',
  ]
elif cpu == 'aarch64'
  defs += [
    # miniBox's aarch64 machine has 4 KiB pages whatever the host's are (16 KiB
    # on Apple silicon, 64 KiB on some kernels), as x86-64 has, and upstream
    # asks for the page and cache line sizes to be named when it cannot know
    # them (its Windows on ARM build names these same two). Only fastmem and
    # the recompilers protect pages, and neither is in this build, so the
    # native reference takes the machine's page as well.
    '-DOVERRIDE_HOST_PAGE_SIZE=0x1000',
    '-DOVERRIDE_HOST_CACHE_LINE_SIZE=64',
    # No code generator at all (patch 0033): upstream has no EE, IOP or VU
    # recompiler for arm64 - its arm64 build interprets - and what it does
    # generate there, the VIF unpackers and the scanline JIT, is written
    # against vixl, which reads CPU ID registers no OS has to let a guest
    # read. The VIF unpack takes upstream's C functions, the rasteriser its
    # C++ path, and nothing in the guest is ever executed that was not linked.
    '-DCHIMERA_NO_CODE_GENERATORS',
    '-DCHIMERA_NO_RECOMPILERS',
    # x86-64's arithmetic, as miniBox's aarch64 machine computes it: no fused
    # multiply-add, and a signed char (PCSX2 is written for one - Apple's arm64
    # ABI has it too, Linux's does not). The guest's cross file carries them
    # as well; here they reach the native reference, or the equivalence gate
    # would compare two different machines.
    '-ffp-contract=off', '-fsigned-char',
  ]
  if get_option('jit_rasterizer')
    error('-Djit_rasterizer=true: an aarch64 build has no code generators (patch 0033)')
  endif
else
  error('miniBox runs on x86-64 and aarch64 only, not ' + cpu)
endif

if not get_option('jit_rasterizer')
  defs += '-DCHIMERA_NO_JIT_RASTERIZER'
endif
# musl carries neither of these glibc extensions, and glibc has both - so this
# is the one place the two flavors are compiled differently, and it is about
# the C LIBRARY rather than about the machine. gettid becomes the sandbox's own
# answer (one thread, id 1); the two sysconf queries become -1, which is "do
# not know", and PCSX2 already handles that by reading /sys, finding nothing,
# and reporting a cache line size of zero - the same answer glibc's sysconf
# gives inside the sandbox, where there is no /sys either.
if meson.is_cross_build()
  defs += [
    '-Dgettid=chimera_gettid',
    '-D_SC_LEVEL1_DCACHE_LINESIZE=-1',
    '-D_SC_LEVEL1_ICACHE_LINESIZE=-1',
    # ...and one more thing musl's world does not have room for: thread-local
    # storage. A sandboxed guest has one thread and its whole state must be
    # visible to the frontend's savestate; a per-thread block is neither, and
    # the guest toolchain rejects it outright.
    '-DCHIMERA_NO_THREAD_LOCAL',
  ]
endif

add_project_arguments(defs, language: ['c', 'cpp'])

inc = include_directories(
  fc,
  fc / 'pcsx2',
  fc / 'common',
  fc / '3rdparty/fmt/include',
  fc / '3rdparty/libchdr/include',
  fc / '3rdparty/lzma/include',
  fc / '3rdparty/fast_float/include',
  fc / '3rdparty/rapidjson/include',
  fc / '3rdparty/simpleini/include',
  fc / '3rdparty/imgui/include',
  fc / '3rdparty/ccc/src',
  fc / '3rdparty/demangler/include',
  fc / '3rdparty/freesurround/include',
  'extern/zlib',
  'extern/zstd/lib',
  fc / '3rdparty/soundtouch',
  fc / '3rdparty/soundtouch/soundtouch',
  fc / '3rdparty/xbyak',
  fc / '3rdparty/include',
  fc / '3rdparty/glad/include',   # the GL loader, for the OpenGL renderer
  fc / '3rdparty/vulkan/include', # the Vulkan headers and allocator, for the Vulkan renderer
  fc / '3rdparty/cpuinfo/include',
  fc / '3rdparty/zydis/include',
  # lz4 comes last: it carries a private xxhash.h, and PCSX2's own copy (in
  # 3rdparty/include) is the one GSXXH.cpp needs the internals of.
  'extern/lz4/lib',
  'waterbox',
  'waterbox/generated',
  'waterbox/arcade',
)

# The GPU bridge's shared contract and its generated opcodes, as a -I rather
# than an include_directories() entry: meson refuses to make an absolute path
# to a directory inside the source tree, and in CI the Chimera checkout (and so
# miniBox) sits inside this repository's workspace. On a developer's machine it
# is ~/chimera, outside the tree, which is why this built here and nowhere else.
add_project_arguments('-I' + mb / 'source/gl', language: ['c', 'cpp'])


# PCSX2 opens its per-title database out of a resources directory at runtime;
# a core has none, so the database is compiled in the same way the shaders are.
# Not optional and not tied to a renderer: without it every PS2 game runs with
# an EMPTY database and loses its own fixes (chimera issue #117).
add_project_arguments('-DCHIMERA_EMBEDDED_GAMEDB', language: ['c', 'cpp'])


# A guest Mesa turns on PCSX2's OpenGL renderer: see waterbox/gl-osmesa.cpp
# for what it is and why it is not a GPU.
mesa = get_option('mesa_guest_dir')
guest_gl = mesa != ''
sources_env = environment()
sources_env.set('CHIMERA_CPU', cpu)
if guest_gl
  sources_env.set('CHIMERA_GUEST_MESA', mesa)
  add_project_arguments(['-DCHIMERA_GUEST_GL', '-DCHIMERA_EMBEDDED_SHADERS'],
    language: ['c', 'cpp'])
  # The Vulkan renderer comes with the hardware renderer too. It has no
  # softpipe behind it: it draws through Chimera's Vulkan bridge on the
  # computer's graphics card, or it is not used (the Renderer setting's
  # "vulkan-hw").
  add_project_arguments(['-DCHIMERA_GUEST_VK'], language: ['c', 'cpp'])
endif
# glslang, for the one function that asks it to compile a shader
# (GS/Renderers/Vulkan/VKShaderCache.cpp): its own headers, and the
# build_info.h its CMake would have generated.
inc_glslang = include_directories('extern/glslang', 'waterbox/glslang-include')

sources_sh = files('waterbox/sources.sh')
core_sources = files(run_command(sources_sh, 'main', env: sources_env, check: true).stdout().strip().split('\n'))
dep_sources = files(run_command(sources_sh, 'deps', env: sources_env, check: true).stdout().strip().split('\n'))

gamedb_cpp = custom_target('chimera-gamedb',
  output: 'chimera-gamedb.cpp',
  command: [find_program('python3'), files('waterbox/gen-gamedb.py'),
    meson.current_source_dir() / fc / 'bin/resources/GameIndex.yaml', '@OUTPUT@'])

# PCSX2's patch collection, the files upstream ships as patches.zip, compiled
# in the same way; each patch in it is a setting of the game's (chimera#371,
# waterbox/gen-pnach.py says why)
pnach_cpp = custom_target('chimera-pnach',
  output: 'chimera-pnach.cpp',
  command: [find_program('python3'), files('waterbox/gen-pnach.py'),
    meson.current_source_dir() / 'extern/pcsx2_patches/patches', '@OUTPUT@'])

# PCSX2 reads its GLSL out of a resources directory; a core has none, so the
# shaders are compiled in (waterbox/gen-shaders.py says why).
gl_sources = []
if guest_gl
  shaders_cpp = custom_target('chimera-shaders',
    output: 'chimera-shaders.cpp',
    command: [find_program('python3'), files('waterbox/gen-shaders.py'),
      meson.current_source_dir() / fc / 'bin/resources', '@OUTPUT@'])
  gl_sources = [shaders_cpp, files('waterbox/gl-osmesa.cpp')]

  # The GPU bridge's guest half: 147 wrappers that hand each GL call to the
  # host, and the context object PCSX2 asks for. Compiled in whenever the GL
  # renderer is, because it costs nothing until a host offers a callback -
  # chimera_gl_bridged() is false and the softpipe draws.
  # Generated from the SHARED table in miniBox, not from a list of our own:
  # opcodes are indices into that master list, so what this core means by an
  # opcode is what every other core and the frontend's host half mean.
  # (mb / 'source/gl/README.md' says why that has to be true.)
  gl_bridge_guest = custom_target('gl-bridge-guest',
    output: ['gl-bridge-guest.cpp', 'gl-bridge-ops.h', 'gl-bridge-host.inc'],
    input: files('waterbox/gl-entry-points.txt'),
    # made again when miniBox's generator or its list changes, not only ours
    depend_files: [mb / 'source/gl/gen-gl-bridge.py', mb / 'source/gl/gl-entry-points.txt'],
    command: [find_program('python3'), mb / 'source/gl/gen-gl-bridge.py',
      meson.current_source_dir() / fc / '3rdparty/glad/include/glad/gl.h',
      mb / 'source/gl/gl-entry-points.txt',
      '@OUTDIR@', '--only', '@INPUT@'])

  gl_sources += [files('waterbox/gl-bridged.cpp'), gl_bridge_guest[0]]
endif

deps_lib = static_library('pcsx2-deps', dep_sources, include_directories: inc)

# ---- Vulkan ---------------------------------------------------------------------
#
# glslang and the guest half of miniBox's Vulkan bridge, linked into the core
# beside the machine. The bridge's guest half is a wrapper per Vulkan command
# that hands the call to the host, generated from the SHARED list in miniBox,
# so an opcode means here what it means to the frontend's host half.
vk_libs = []
if guest_gl
  glslang_sources = files(run_command(sources_sh, 'glslang', env: sources_env, check: true).stdout().strip().split('\n'))
  # "-Dthread_local=": glslang keeps its allocator per thread. The guest has
  # one thread that compiles shaders and keeps no thread-local storage of its
  # own making, so the two variables are ordinary ones.
  # "-include cstdint": this glslang names uint32_t in SPIRV/SpvBuilder.h
  # without including <cstdint>, and from GCC 15 libstdc++'s other headers no
  # longer bring it in.
  # (waterbox/generated is where the header every file here is given first lives)
  vk_libs += static_library('glslang', glslang_sources,
    include_directories: [inc_glslang, include_directories('waterbox/generated')],
    cpp_args: ['-DENABLE_OPT=0', '-Dthread_local=', '-include', 'cstdint', '-w'])
  vk_bridge = custom_target('vk-bridge',
    output: ['vk-bridge-guest.c', 'vk-bridge-ops.h', 'vk-bridge-host.inc'],
    # made again when miniBox's generator or its list changes: without this
    # a new miniBox was built against the old bridge and did not compile
    depend_files: files(mb / 'source/vk/gen-vk-bridge.py', mb / 'source/vk/vk-entry-points.txt'),
    command: [find_program('python3'), mb / 'source/vk/gen-vk-bridge.py',
      mb / 'extern/vulkan-headers/registry/vk.xml',
      mb / 'source/vk/vk-entry-points.txt', '@OUTDIR@'])
  vk_libs += static_library('vk-bridge-guest', [files(mb / 'source/vk/vk-guest.c'), vk_bridge[0], vk_bridge[1]],
    include_directories: include_directories('waterbox/generated'),
    c_args: ['-I' + mb / 'source/vk', '-I' + mb / 'extern/vulkan-headers/include', '-I' + meson.current_build_dir()])
endif


# What a sandbox answers differently from a desktop. Each file says what it
# refuses and why; none of them patch upstream.
driver_sources = files(
  'waterbox/cinterface.cpp',
  'waterbox/game-database.cpp',
  'waterbox/host.cpp',
  'waterbox/host-sys.cpp',
  'waterbox/gs-device.cpp',
  'waterbox/gs-shadow.cpp',
  'waterbox/audio-stream.cpp',
  'waterbox/stubs/frontend.cpp',
  'waterbox/stubs/peripherals.cpp',
  'waterbox/stubs/refused.cpp',
  'waterbox/stubs/host-stubs.cpp',
  'waterbox/stubs/posix-stubs.cpp',
)
# the per-title database, flattened out of the pinned submodule at build time
driver_sources += gamedb_cpp
# ...and the patch collection, out of its own
driver_sources += pnach_cpp

# The NAMCO board: the JVS I/O board, the ATA/ATAPI drive, the UART to a drive
# board, the settings SRAM and the board RAM that make a PlayStation 2 into a
# System 246 or 256. They come from PS2Homebrew-arcade/pcsx2x6 (GPL-3.0+, the
# licence this package already carries) and they sit BESIDE upstream rather
# than inside it - which is how they were written, and what keeps a pin bump
# the pin-bump cost to the handful of hook sites in patch 0023 rather than a merge.
arcade_sources = files(
  'waterbox/arcade/chimera-arcade.cpp',
  'waterbox/arcade/ACATA.cpp',
  'waterbox/arcade/ACATAPI.cpp',
  'waterbox/arcade/ACATA_IO.cpp',
  'waterbox/arcade/ACATA_IO_CHD.cpp',
  'waterbox/arcade/ACCORE.cpp',
  'waterbox/arcade/ACJV.cpp',
  'waterbox/arcade/ACRAM.cpp',
  'waterbox/arcade/ACSRAM.cpp',
  'waterbox/arcade/ACUART.cpp',
  'waterbox/arcade/ACUART_GLUE.cpp',
)
driver_sources += arcade_sources

if meson.is_cross_build()
  # ---- the guest: core.wbx --------------------------------------------------
  mbdir = meson.get_external_property('minibox_dir')
  mbuild = meson.get_external_property('minibox_build')
  sr = meson.get_external_property('guest_sysroot')

  # Mesa, for the guest. Its static archives are linked in a group because they
  # refer to each other both ways, and the osmesa target's own object comes
  # separately: the shared library it belongs to cannot be built for a guest
  # (-fno-pic, -mcmodel=large), but osmesa_create_screen lives in it.
  mesa_link = []
  if guest_gl
    mesa_archives = run_command('find', mesa / 'build-guest2', '-name', '*.a',
      check: true).stdout().strip().split('\n')
    mesa_target = run_command('find', mesa / 'build-guest2/src/gallium/targets/osmesa',
      '-name', 'target.c.o', check: true).stdout().strip().split('\n')
    # Mesa declares pthread_mutexattr_* WEAK as a build workaround. Statically
    # linked they would resolve to address zero, and Mesa calls null the first
    # time it makes a recursive mutex.
    mesa_link = mesa_target + ['-Wl,--start-group'] + mesa_archives + ['-Wl,--end-group',
      '-Wl,-u,pthread_mutexattr_init', '-Wl,-u,pthread_mutexattr_settype',
      '-Wl,-u,pthread_mutexattr_destroy']
  endif

  # On aarch64, linked as core-linked.wbx and finished as core.wbx by
  # miniBox's wbx-tp-rewrite.py: miniBox's aarch64 machine keeps the guest's
  # thread pointer in a word of memory, not TPIDR_EL0 (where macOS writes the
  # CPU number at every context switch; its MACHINE-SPEC, "aarch64"), and the
  # script turns every read of the register the compiler emitted for a thread
  # local into a read of that word. Its host refuses an aarch64 image that
  # still reads the register. x86-64 has nothing to rewrite: there core.wbx
  # is the link itself, and build-package.sh adds the list of its
  # thread-pointer loads an Intel Mac patches (the same script, in place).
  rewrite_tp = cpu == 'aarch64'
  tp_rewrite = mbdir / 'source/guest/wbx-tp-rewrite.py'
  if rewrite_tp and not import('fs').exists(tp_rewrite)
    error('miniBox at ' + mbdir + ' predates the aarch64 thread-pointer slot (no source/guest/wbx-tp-rewrite.py): update it')
  endif
  core_linked = executable(rewrite_tp ? 'core-linked' : 'core', core_sources + driver_sources + gl_sources,
    name_suffix: 'wbx',
    include_directories: [inc, inc_glslang],
    link_with: [deps_lib] + vk_libs,
    link_args: mesa_link + [
      '-static', '-no-pie',
      '-Wl,--eh-frame-hdr', '-Wl,-O2', '-Wl,--no-relax',
      '-Wl,-z,stack-size=8388608',
      '-T', mbdir / 'source/guest/linkscript.T',
      '-Wl,-u,pthread_once', '-Wl,-u,pthread_cond_wait',
      '-Wl,-u,pthread_cond_broadcast', '-Wl,-u,pthread_key_create',
      mbuild / 'source/guest/cxxglue.c.o',
      mbuild / 'source/guest/emulibc.c.o',
      '-L' + sr / 'lib', '-lstdc++', '-lgcc', '-lgcc_eh', '-lc'])
  core_wbx = core_linked
  if rewrite_tp
    core_wbx = custom_target('core.wbx',
      input: core_linked,
      output: 'core.wbx',
      command: [find_program('python3'), tp_rewrite, '@INPUT@', '@OUTPUT@'],
      build_by_default: true)
  endif

  # On every link: is this core machine code for its CPU and not for one OS?
  # On aarch64 that means x18 left alone (-ffixed-x18 in setup-guest.sh and
  # setup-mesa.sh) and no system calls or system registers of its own, in
  # everything built here - this build tree and the guest Mesa. On x86-64 it
  # has nothing to check. waterbox/check-portable.sh says why.
  portable_inputs = [meson.current_build_dir()]
  if guest_gl
    portable_inputs += mesa / 'build-guest2'
  endif
  custom_target('check-portable',
    input: core_wbx,
    output: 'core.wbx.portable',
    command: [sh, '-c', 'wbx="$1"; stamp="$2"; shift 2; sh "$0" "$wbx" "$@" && : > "$stamp"',
      files('waterbox/check-portable.sh'), '@INPUT@', '@OUTPUT@'] + portable_inputs,
    build_by_default: true)
else
  # ---- the native reference and the sandbox driver --------------------------
  threads = dependency('threads')
  dl = meson.get_compiler('c').find_library('dl', required: false)
  m = meson.get_compiler('c').find_library('m', required: false)

  executable('run-native', core_sources + driver_sources + files('waterbox/run-native.c'),
    include_directories: [include_directories('waterbox/native-shim'), inc],
    c_args: ['-I' + mb / 'source/guest/include', '-I' + mb / 'extern/jsmn'],
    cpp_args: ['-I' + mb / 'source/guest/include', '-I' + mb / 'extern/jsmn'],
    link_with: [deps_lib],
    dependencies: [threads, dl, m])

  mbhost = mb / 'build/meson-cpp/source/host'

  # The GPU bridge's HOST half (-Dgl_bridge=true): a real GL context outside the
  # sandbox, and the dispatcher a guest reaches it through. It is the only part
  # of this core that depends on the machine it runs on, so it is opt-in and it
  # lives in the runner rather than in the core package - a .chimeraCore is a
  # guest binary, and this is host code by definition.
  bridge_sources = []
  bridge_args = []
  bridge_deps = []
  if get_option('gl_bridge')
    # glad on the host too: Windows' opengl32.dll exports OpenGL 1.1 and
    # nothing else, so everything past it is fetched at runtime - and loading
    # the same way on Linux keeps ONE dispatcher rather than two.
    gl_bridge_host = custom_target('gl-bridge-host',
      output: ['gl-bridge-host.inc', 'gl-bridge-ops.h', 'gl-bridge-guest.cpp'],
      depend_files: [mb / 'source/gl/gen-gl-bridge.py', mb / 'source/gl/gl-entry-points.txt'],
      command: [find_program('python3'), mb / 'source/gl/gen-gl-bridge.py',
        meson.current_source_dir() / fc / '3rdparty/glad/include/glad/gl.h',
        mb / 'source/gl/gl-entry-points.txt', '@OUTDIR@'])

    bridge_sources = [files('waterbox/gl-host.c', fc / '3rdparty/glad/src/gl.c'),
      gl_bridge_host[0]]
    bridge_args = ['-DCHIMERA_GL_BRIDGE',
      '-I' + meson.current_source_dir() / 'waterbox',
      '-I' + mb / 'source/gl',
      '-I' + meson.current_source_dir() / fc / '3rdparty/glad/include']
    # the generated ops header lands in the target's private dir
    bridge_args += ['-I' + meson.current_build_dir()]
    bridge_deps = [meson.get_compiler('c').find_library('EGL', required: true)]

    # The Vulkan bridge's host half, the same way: miniBox's one file, with
    # its dispatch generated from the shared list. It links against nothing -
    # the computer's Vulkan loader is looked for when a core asks - so a
    # machine without Vulkan loses the Vulkan renderer's checks and nothing
    # else.
    vk_bridge_host = custom_target('vk-bridge-host',
      output: ['vk-bridge-host.inc', 'vk-bridge-ops.h', 'vk-bridge-guest.c'],
      depend_files: files(mb / 'source/vk/gen-vk-bridge.py', mb / 'source/vk/vk-entry-points.txt'),
      command: [find_program('python3'), mb / 'source/vk/gen-vk-bridge.py',
        mb / 'extern/vulkan-headers/registry/vk.xml',
        mb / 'source/vk/vk-entry-points.txt', '@OUTDIR@'])
    bridge_sources += [files(mb / 'source/vk/vk-host.c'), vk_bridge_host[0], vk_bridge_host[1]]
    bridge_args += ['-DCHIMERA_VK_BRIDGE', '-I' + mb / 'source/vk', '-I' + mb / 'extern/vulkan-headers/include']
    bridge_deps += [dl]
  endif

  # The sandbox runner is not part of the machine: it drives core.wbx from
  # outside, so it wants neither the machine's includes nor its shim.
  executable('run-wbx', files('waterbox/run-wbx.c') + bridge_sources,
    c_args: ['-I' + mb / 'source/host', '-I' + meson.current_source_dir() / 'waterbox/generated'] + bridge_args,
    dependencies: bridge_deps,
    link_args: [mbhost / 'libminiboxhost.so', '-Wl,-rpath,' + mbhost])
endif
