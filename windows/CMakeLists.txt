cmake_minimum_required(VERSION 3.28)
# RC builds the add-on's version resource.
project(PrismShadeWindowsFoundation LANGUAGES CXX)

if(WIN32)
   enable_language(RC)
endif()

set(PRISMSHADE_ADDON_VERSION_MAJOR 0)
set(PRISMSHADE_ADDON_VERSION_MINOR 3)
set(PRISMSHADE_ADDON_VERSION_PATCH 0)
# Dynamic CRT for every target in this project.  Two reasons, both load-bearing:
#  - PrismShadeRuntime is manual-mapped, so there is no CRT initialisation; the
#    static CRT heap (_crtheap) is null at entry and the first operator new dies.
#    /MD keeps the heap in ucrtbase.dll, which the target already has loaded.
#  - the static libs (transport, pipe, control_pipe, overlay_window) are compiled
#    into several executables, and a /MD lib next to /MT objects fails to link
#    with LNK2038 for every one of them.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

include(CTest)

# The Direct3D 11 PrismShade FX engine. It builds on its own too; here it supplies
# the proxy and the menu with their runtime.
if(NOT TARGET prismfx)
   add_subdirectory(engine)
endif()

set(PRISMSHADE_WINDOWS_OVERLAY_NAME "eurotrucks2.exe" CACHE STRING "Windows overlay executable filename")
option(PRISMSHADE_RUNTIME_DIAG "Write the raw runtime step log to C:\\Users\\Public\\ps_rt.log. Leave off for hardened builds." OFF)
# Release hardening (tools/harden/build.ps1 sets this): whole-program
# optimisation across every shipped target, no PDB, no incremental state.  /GL
# lets the linker inline across translation units, which removes the call
# structure and the per-function boundaries a reader recovers by inspecting the
# shipped image; the metadata pass that follows the build is pe_scrub.py.
option(PRISMSHADE_HARDENED "Build shipped targets with whole-program optimisation and no debug information." OFF)
# Build-time encryption of marked string and integer literals (tools/msprotect.py).
# Off for development: the macros expand to their arguments, so nothing changes.
# The spoofed distribution turns it on, which removes the configuration templates,
# pipe names and kit prose from .rdata.
option(PRISMSHADE_PROTECT "Encrypt marked string and integer literals at build time." OFF)
if(PRISMSHADE_PROTECT)
   find_package(Python3 REQUIRED COMPONENTS Interpreter)
   set(PRISMSHADE_PROTECT_OUTPUT "${CMAKE_BINARY_DIR}/generated/MSProtectData.h")
   execute_process(
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/msprotect.py"
              --root "${CMAKE_CURRENT_SOURCE_DIR}/.."
              generate --output "${PRISMSHADE_PROTECT_OUTPUT}"
      RESULT_VARIABLE protect_result)
   if(NOT protect_result EQUAL 0)
      message(FATAL_ERROR "msprotect generation failed")
   endif()
   include_directories("${CMAKE_BINARY_DIR}/generated")
   add_compile_definitions(MS_PROTECT_ENABLED=1)
endif()
set_property(CACHE PRISMSHADE_WINDOWS_OVERLAY_NAME PROPERTY STRINGS "overlay.exe" "eurotrucks2.exe")
if(NOT PRISMSHADE_WINDOWS_OVERLAY_NAME STREQUAL "overlay.exe"
   AND NOT PRISMSHADE_WINDOWS_OVERLAY_NAME STREQUAL "eurotrucks2.exe")
   message(FATAL_ERROR "The Windows overlay name must be overlay.exe or eurotrucks2.exe.")
endif()
set(nvidia_filename_experiment "false")
if(PRISMSHADE_WINDOWS_OVERLAY_NAME STREQUAL "eurotrucks2.exe")
   set(nvidia_filename_experiment "true")
endif()
configure_file(platform/MSWindowsHost.h.in "${CMAKE_BINARY_DIR}/generated/MSWindowsHost.h" @ONLY)
file(WRITE "${CMAKE_BINARY_DIR}/artifacts/windows-kit.json"
   "{\"overlay_executable\":\"${PRISMSHADE_WINDOWS_OVERLAY_NAME}\"}\n")

add_library(prismshade_windows_transport STATIC transport/MSWindowsFrame.cpp transport/MSDepthPacket.cpp
   transport/MSDepthCodec.cpp transport/MSRecording.cpp)
target_link_libraries(prismshade_windows_transport PUBLIC ntdll)
target_include_directories(prismshade_windows_transport PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/transport")
target_compile_features(prismshade_windows_transport PUBLIC cxx_std_17)
set_target_properties(prismshade_windows_transport PROPERTIES CXX_EXTENSIONS OFF)

function(prismshade_windows_warnings target)
   if(MSVC)
      target_compile_options(${target} PRIVATE /W4 /WX /permissive-)
   else()
      target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror)
   endif()
endfunction()

prismshade_windows_warnings(prismshade_windows_transport)

# The spoofed variant. Off for every normal build: these are the hooks a
# distribution image adds, and nothing in development should trip them. The
# builder in tools/build-spoofed.ps1 configures its own tree with this on.
option(PRISMSHADE_SPOOF "Build the spoofed variant: anti-debug, header wipe, scrubbed images" OFF)
if(PRISMSHADE_SPOOF)
   message(STATUS "PrismShade: spoofed build")
   add_compile_definitions(PRISMSHADE_SPOOF=1)
endif()
add_library(prismshade_spoof STATIC hardening/MSSpoof.cpp hardening/MSIntegrity.cpp)
if(PRISMSHADE_SPOOF)
   # End-to-end check of the guard: guard the binary, run it, patch .text, run it
   # again and expect the refusal. Built only in the spoofed tree.
   add_executable(prismshade_spoof_selftest tests/MSSpoofSelfTest.cpp)
   target_link_libraries(prismshade_spoof_selftest PRIVATE prismshade_spoof)
   target_compile_features(prismshade_spoof_selftest PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_spoof_selftest)
   if(BUILD_TESTING)
      # The guard is fail-closed now: an image without the build's guard trailer
      # refuses, so these only pass in a tree staged by tools/build-spoofed.ps1.
      add_test(NAME prismshade_spoof_self COMMAND prismshade_spoof_selftest)
      set_tests_properties(prismshade_spoof_self PROPERTIES TIMEOUT 60)
      # The header wipe against the image's own exception directory: a throw
      # that has to unwind through a frame.  A terminate here is the finding.
      add_test(NAME prismshade_spoof_guarded COMMAND prismshade_spoof_selftest --guarded-thread)
      set_tests_properties(prismshade_spoof_guarded PROPERTIES TIMEOUT 60)
   endif()
endif()
target_include_directories(prismshade_spoof PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/hardening")
target_compile_features(prismshade_spoof PUBLIC cxx_std_17)
prismshade_windows_warnings(prismshade_spoof)

# The menu's host-free parts: which effects are listed, which widget a
# uniform draws with, and the window preferences. Portable, so the unit tests
# run wherever the repository builds.
add_library(prismshade_menu_model STATIC addon/MSMenuModel.cpp addon/MSMenuPrefs.cpp addon/MSEffectFiles.cpp addon/MSMaterialColor.cpp)
target_include_directories(prismshade_menu_model PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/addon")
target_compile_features(prismshade_menu_model PUBLIC cxx_std_17)
set_target_properties(prismshade_menu_model PROPERTIES CXX_EXTENSIONS OFF)
prismshade_windows_warnings(prismshade_menu_model)

if(WIN32)
   enable_language(C)
   # Hardened release (tools/harden/build.ps1): /GL on every shipped target, /Gy
   # so unused COMDATs fold away, /LTCG at link, and no PDB at all.  Inlining
   # across translation units is what removes the per-function call structure a
   # reader would otherwise recover from the shipped image.
   function(prismshade_windows_harden target)
      if(NOT PRISMSHADE_HARDENED OR NOT MSVC)
         return()
      endif()
      # /GL + /LTCG are deliberately absent: the whole-program build inlined
      # across translation units and produced an injector the Roblox client
      # refuses at startup ("third-party software is interfering with Roblox"),
      # where the same source built without it runs clean.
      target_compile_options(${target} PRIVATE $<$<CONFIG:Release>:/Gy /Gw /O2 /Oi>)
      target_link_options(${target} PRIVATE $<$<CONFIG:Release>:/OPT:REF /OPT:ICF /INCREMENTAL:NO>)
      set_target_properties(${target} PROPERTIES
         INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
         COMPILE_PDB_OUTPUT_DIRECTORY_RELEASE ""
         PDB_OUTPUT_DIRECTORY_RELEASE "")
   endfunction()
   add_compile_definitions(UNICODE _UNICODE)
   set(PRISMSHADE_BUILD_ID "development" CACHE STRING "Build identifier written to process logs")
   add_compile_definitions(PRISMSHADE_BUILD_ID="${PRISMSHADE_BUILD_ID}")
   if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
      message(FATAL_ERROR "The Windows depth test requires an x64 build.")
   endif()
   add_library(prismshade_windows_pipe STATIC transport/MSWindowsPipe.cpp)
   target_include_directories(prismshade_windows_pipe PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/transport")
   target_compile_features(prismshade_windows_pipe PUBLIC cxx_std_17)
   prismshade_windows_warnings(prismshade_windows_pipe)
   add_library(prismshade_control_pipe STATIC controller/MSControlPipe.cpp)
   target_compile_features(prismshade_control_pipe PUBLIC cxx_std_17)
   target_link_libraries(prismshade_control_pipe PUBLIC prismshade_windows_pipe advapi32)
   prismshade_windows_warnings(prismshade_control_pipe)
   add_library(prismshade_overlay_window STATIC overlay/MSOverlayWindow.cpp)
   target_compile_features(prismshade_overlay_window PUBLIC cxx_std_17)
   target_link_libraries(prismshade_overlay_window PUBLIC user32 dwmapi)
   prismshade_windows_warnings(prismshade_overlay_window)
   add_executable(prismshade-injector loaders/MSWindowsInjector.cpp loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSLoaderInject.cpp loaders/MSNtSyscall.cpp loaders/MSDebugHold.cpp external/MSExternalReader.cpp external/MSDepthRaster.cpp external/MSExternalDepth.cpp external/MSExternalScene.cpp proxy/MSProxyDepth.cpp)
   target_compile_features(prismshade-injector PRIVATE cxx_std_17)
   target_link_libraries(prismshade-injector PRIVATE prismshade_windows_transport prismshade_windows_pipe d3d11)
   prismshade_windows_warnings(prismshade-injector)

   # Same entry points without the requireAdministrator manifest: the runtime
   # injector only needs rights on a same-user client, and asking for elevation
   # makes a live test impossible from a normal desktop session.
   add_executable(prismshade-injector-unelevated loaders/MSWindowsInjector.cpp loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSLoaderInject.cpp loaders/MSNtSyscall.cpp loaders/MSDebugHold.cpp external/MSExternalReader.cpp external/MSDepthRaster.cpp external/MSExternalDepth.cpp external/MSExternalScene.cpp proxy/MSProxyDepth.cpp)
   target_compile_features(prismshade-injector-unelevated PRIVATE cxx_std_17)
   target_link_libraries(prismshade-injector-unelevated PRIVATE prismshade_windows_transport prismshade_windows_pipe d3d11)
   prismshade_windows_warnings(prismshade-injector-unelevated)
   if(MSVC)
      target_link_options(prismshade-injector-unelevated PRIVATE "/MANIFESTUAC:level='asInvoker'")
   endif()
   add_executable(injector WIN32 controller/MSWindowsController.cpp platform/MSLogCrypto.cpp loaders/MSWindowsInjector.cpp loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSLoaderInject.cpp loaders/MSNtSyscall.cpp external/MSExternalReader.cpp external/MSDepthRaster.cpp external/MSExternalDepth.cpp external/MSExternalScene.cpp proxy/MSProxyDepth.cpp "${CMAKE_BINARY_DIR}/generated/MSControllerIcon.rc")

   # Bring-up comparison probe: maps the runtime with the external mapper.
   # The probe needs the reference mapper, which is not part of this tree.  Build
   # it only where that source actually exists instead of pinning another
   # developer's disk into configure.
   set(PRISMSHADE_MAPPINGDLL_DIR "" CACHE PATH "Directory holding MappingDLL's Manual/mmap.cpp")
   if(PRISMSHADE_MAPPINGDLL_DIR AND EXISTS "${PRISMSHADE_MAPPINGDLL_DIR}/mmap.cpp")
      add_executable(ps_map_probe tests/MSMapProbe.cpp "${PRISMSHADE_MAPPINGDLL_DIR}/mmap.cpp")
      target_include_directories(ps_map_probe PRIVATE "${PRISMSHADE_MAPPINGDLL_DIR}")
   endif()
   target_compile_definitions(injector PRIVATE PRISMSHADE_CONTROLLER)
   target_compile_features(injector PRIVATE cxx_std_17)
   target_include_directories(injector PRIVATE "${CMAKE_BINARY_DIR}/generated")
   target_link_libraries(injector PRIVATE prismshade_overlay_window prismshade_control_pipe prismshade_windows_transport prismshade_windows_pipe prismshade_spoof user32 shell32 advapi32)
   prismshade_windows_warnings(injector)
   prismshade_windows_harden(injector)
   # One log key per build. The controller seals the previous session's logs with
   # it and PrismShade-LogView.exe is compiled with the same key, so a viewer
   # reads only its own build's logs.
   if(DEFINED PRISMSHADE_LOG_KEY_HEX AND NOT PRISMSHADE_LOG_KEY_HEX STREQUAL "")
      target_compile_definitions(injector PRIVATE PRISMSHADE_LOG_KEY_HEX="${PRISMSHADE_LOG_KEY_HEX}")
   endif()
   add_executable(prismshade-logview WIN32 tools/MSLogView.cpp platform/MSLogCrypto.cpp)
   target_compile_features(prismshade-logview PRIVATE cxx_std_17)
   target_link_libraries(prismshade-logview PRIVATE comdlg32 user32)
   set_target_properties(prismshade-logview PROPERTIES OUTPUT_NAME "PrismShade-LogView")
   if(DEFINED PRISMSHADE_LOG_KEY_HEX AND NOT PRISMSHADE_LOG_KEY_HEX STREQUAL "")
      target_compile_definitions(prismshade-logview PRIVATE PRISMSHADE_LOG_KEY_HEX="${PRISMSHADE_LOG_KEY_HEX}")
   endif()
   prismshade_windows_warnings(prismshade-logview)
   add_executable(prismshade-logcrypt-test tests/MSLogCryptoTests.cpp platform/MSLogCrypto.cpp)
   target_compile_features(prismshade-logcrypt-test PRIVATE cxx_std_17)
   target_compile_definitions(prismshade-logcrypt-test PRIVATE PRISMSHADE_LOG_KEY_HEX="000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f")
   prismshade_windows_warnings(prismshade-logcrypt-test)
   add_test(NAME prismshade_logcrypt COMMAND prismshade-logcrypt-test)
   add_executable(prismshade-depth overlay/MSDepthViewer.cpp)
   target_link_libraries(prismshade-depth PRIVATE prismshade_windows_transport prismshade_windows_pipe gdi32 user32)
   prismshade_windows_warnings(prismshade-depth)
   add_library(prismshade_overlay_render STATIC overlay/MSOverlayRender.cpp
      overlay/MSInteropPresenter.cpp overlay/MSFrameGenBackend.cpp
      overlay/MSRayTracing.cpp overlay/MSNeuralRendering.cpp overlay/MSWeatherSystem.cpp
      overlay/MSMotionVectors.cpp overlay/MSDepthProbe.cpp overlay/MSDepthSamples.cpp)
   target_include_directories(prismshade_overlay_render PUBLIC
      "${CMAKE_BINARY_DIR}/generated")
   target_include_directories(prismshade_overlay_render SYSTEM PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/streamline/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/fidelityfx/api/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/fidelityfx/framegeneration/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/fidelityfx/upscalers/include")
   target_link_libraries(prismshade_overlay_render PUBLIC prismshade_windows_transport
      d3d11 d3d12 dxgi d3dcompiler dwmapi windowscodecs ole32)
   prismshade_windows_warnings(prismshade_overlay_render)
   # The offline renderer: a take back through the chain without the game. Its own
   # process, because the overlay is a Present hook - decode, resample, encode is
   # what a render can honestly do.
   add_executable(prismshade-render render/MSRendererMain.cpp render/MSColorScale.cpp
      render/MSOfflineInterp.cpp overlay/MSRecorder.cpp)
   target_compile_features(prismshade-render PRIVATE cxx_std_17)
   target_include_directories(prismshade-render PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/render"
      "${CMAKE_CURRENT_SOURCE_DIR}/engine")
   target_link_libraries(prismshade-render PRIVATE prismshade_windows_transport prismfx
      d3d11 dxgi d3dcompiler mfplat mfreadwrite mfuuid ole32)
   prismshade_windows_warnings(prismshade-render)
   add_executable(overlay WIN32 overlay/MSWindowsOverlay.cpp overlay/MSOverlayFeed.cpp overlay/MSAnselPace.cpp overlay/MSWindowCapture.cpp
      overlay/MSDesktopCapture.cpp overlay/MSOverlayCapture.cpp overlay/MSOverlayVersion.rc overlay/MSRecorder.cpp)
   get_filename_component(overlay_name "${PRISMSHADE_WINDOWS_OVERLAY_NAME}" NAME_WE)
   set_target_properties(overlay PROPERTIES OUTPUT_NAME "${overlay_name}")
   target_include_directories(overlay PRIVATE "${CMAKE_BINARY_DIR}/generated")
   target_link_libraries(overlay PRIVATE prismshade_overlay_render prismshade_overlay_window prismshade_control_pipe prismshade_spoof user32 shell32 dwmapi winmm)
   prismshade_windows_warnings(overlay)
   prismshade_windows_harden(overlay)
   # These three read and write another process: the host needs a handle with
   # VM rights on the client, the controller drives it, the overlay draws over
   # it.  Asking in the manifest means they are elevated on every launch instead
   # of failing later with access-denied.  The launcher that starts them is a
   # separate Tauri binary and elevates itself before it spawns anything.
   if(MSVC)
      foreach(elevated_target prismshade-injector injector overlay)
         target_link_options(${elevated_target} PRIVATE "/MANIFESTUAC:level='requireAdministrator'")
      endforeach()
   endif()
   # The dxgi.dll proxy: the only delivery route into the client that is not an
   # injector.  The loader maps it because of its name, and it forwards to the
   # system dxgi while sampling the depth surface at the sky pass.
   add_library(PrismShadeDxgiProxy SHARED proxy/MSDxgiProxy.cpp proxy/MSProxyDepth.cpp
      proxy/MSProxyEffects.cpp proxy/MSSkyCluster.cpp proxy/dxgi.def)
   # A proxy must sit beside the executable it proxies, so the test and the kit
   # both point at the build tree's own copy.
   set_target_properties(PrismShadeDxgiProxy PROPERTIES PREFIX "" OUTPUT_NAME "dxgi")
   target_compile_features(PrismShadeDxgiProxy PRIVATE cxx_std_17)
   target_link_libraries(PrismShadeDxgiProxy PRIVATE prismfx d3d11 dxgi)
   # The overlay loads the engine from beside its executable as PrismShadeEngine.dll.
   # The exports live in this build, so stage a copy under the name the overlay opens.
   add_custom_command(TARGET PrismShadeDxgiProxy POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
         "$<TARGET_FILE:PrismShadeDxgiProxy>"
         "$<TARGET_FILE_DIR:PrismShadeDxgiProxy>/PrismShadeEngine.dll"
      COMMENT "Staging PrismShadeEngine.dll beside the overlay")
   prismshade_windows_warnings(PrismShadeDxgiProxy)
   # The producer image the mapper delivers.  Same hook code as the proxy, but
   # built with the static CRT and entered at ProducerMain: the dynamic-CRT build
   # died before its first trace line when it was mapped (the host logged
   # "entry-incomplete started=1 stage=3 control=lost"), because the CRT's own
   # initialiser runs before any of our code and the mapper needs our entry.
   add_library(PrismShadeProducer SHARED proxy/MSProxyDepth.cpp
      proxy/MSSkyCluster.cpp proxy/MSProducerEntry.cpp
      ../third_party/minhook/src/hde/hde64.c)
   target_include_directories(PrismShadeProducer PRIVATE ../third_party/minhook/src/hde)
   if(MSVC)
      # Vendored length decoder: its warnings are not this project's.
      set_source_files_properties(../third_party/minhook/src/hook.c
         ../third_party/minhook/src/buffer.c ../third_party/minhook/src/trampoline.c
         ../third_party/minhook/src/hde/hde64.c PROPERTIES COMPILE_OPTIONS "/W0")
   endif()
   set_target_properties(PrismShadeProducer PROPERTIES PREFIX "" OUTPUT_NAME "PrismShadeProducer")
   target_compile_features(PrismShadeProducer PRIVATE cxx_std_17)
   target_link_libraries(PrismShadeProducer PRIVATE d3d11 dxgi)
   if(MSVC)
      set_property(TARGET PrismShadeProducer PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
      target_link_options(PrismShadeProducer PRIVATE "/MANIFEST:NO" "/ENTRY:ProducerStartup")
      # /ENTRY drops the CRT's default libraries; the static runtime is
      # still what this image is built against.
      target_link_libraries(PrismShadeProducer PRIVATE libcmt libvcruntime libucrt)
   endif()
   prismshade_windows_warnings(PrismShadeProducer)
   prismshade_windows_harden(PrismShadeProducer)
   # The internal producer the merge runs on: manual-mapped into the client,
   # no thread, no pipe, no code-page patch.  It writes the shared depth handle
   # into the bridge page the external host already reads.
   add_library(PrismShadeDepthStub SHARED stub/MSDepthStub.cpp proxy/MSSkyCluster.cpp
      ../third_party/minhook/src/hde/hde64.c)
   target_include_directories(PrismShadeDepthStub PRIVATE
      ../third_party/minhook/src/hde)
   if(MSVC)
      # Vendored length decoder: its warnings are not this project's, and the
      # project builds with warnings as errors.
      set_source_files_properties(../third_party/minhook/src/hde/hde64.c PROPERTIES
         COMPILE_OPTIONS "/W0")
   endif()
   # The file name is also the string the loader writes into the target and the
   # one an analyst reads out of the injector, so it carries no product name.
   set_target_properties(PrismShadeDepthStub PROPERTIES PREFIX "" OUTPUT_NAME "graphics_cache")
   # The depth supervisor maps this image as PrismShadeDepthStub.dll.  A second
   # copy under that name is emitted here so every kit step can copy it by name;
   # a kit that kept an older PrismShadeDepthStub.dll is the failure that reads
   # as "depth refuses to work" - the old image publishes no bridge at all.
   add_custom_command(TARGET PrismShadeDepthStub POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
         "$<TARGET_FILE:PrismShadeDepthStub>"
         "$<TARGET_FILE_DIR:PrismShadeDepthStub>/PrismShadeDepthStub.dll"
      COMMENT "Emitting the stub under the name the depth supervisor maps")
   if(MSVC)
      # No embedded manifest in the mapped image.  The linker's default
      # asInvoker manifest is a .rsrc section that lands in the client's memory
      # and is a structural tell on its own (the YARA set in the current
      # Hyperion build carries mod_has_* / m-* rules aimed at exactly this).
      target_link_options(PrismShadeDepthStub PRIVATE "/MANIFEST:NO")
      target_compile_options(PrismShadeDepthStub PRIVATE /Os /GF)

# Hyperion's YARA pass only inspects executable allocations of 0xA000 bytes or
# more (learned from the reversals.space post).  The disguised section view
# makes each code section's pages private, so every code section must stay
# under 0xA000 bytes: keep read-only data out of .text and split the code
# between .text and .text2 (code_seg in MSDepthStub.cpp).
if (MSVC)
   target_link_options(PrismShadeDepthStub PRIVATE /OPT:REF /OPT:ICF)
endif()

   endif()
   target_compile_features(PrismShadeDepthStub PRIVATE cxx_std_17)
   target_link_libraries(PrismShadeDepthStub PRIVATE d3d11 dxgi)
   prismshade_windows_warnings(PrismShadeDepthStub)
   add_executable(prismshade_stub_self_test tests/MSStubSelfTest.cpp)
   target_compile_features(prismshade_stub_self_test PRIVATE cxx_std_17)
   target_link_libraries(prismshade_stub_self_test PRIVATE d3d11 dxgi)
   prismshade_windows_warnings(prismshade_stub_self_test)
   add_dependencies(prismshade_stub_self_test PrismShadeDepthStub)
   add_test(NAME prismshade_stub_self
      COMMAND prismshade_stub_self_test $<TARGET_FILE:PrismShadeDepthStub>)
   set_tests_properties(prismshade_stub_self PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
      SKIP_RETURN_CODE 3 LABELS gpu)
   # Cross-process survival bench: a disposable D3D11 target the mapper owns and
   # elevates nothing for, so the delivery path is exercised without the game.
   add_executable(prismshade_depth_target tests/MSDepthTarget.cpp)
   target_compile_features(prismshade_depth_target PRIVATE cxx_std_17)
   target_link_libraries(prismshade_depth_target PRIVATE d3d11 dxgi d3dcompiler dbghelp)
   prismshade_windows_warnings(prismshade_depth_target)
   add_executable(prismshade_map_bench tests/MSDepthMapTest.cpp loaders/MSManualMap.cpp
      loaders/MSTpDispatch.cpp loaders/MSNtSyscall.cpp)
   target_compile_features(prismshade_map_bench PRIVATE cxx_std_17)
   target_link_libraries(prismshade_map_bench PRIVATE prismshade_windows_transport
      prismshade_windows_pipe d3d11 dxgi)
   prismshade_windows_warnings(prismshade_map_bench)
   add_dependencies(prismshade_map_bench PrismShadeDepthStub prismshade_depth_target)
   add_executable(prismshade-depth-host tests/MSDepthHost.cpp)
   target_include_directories(prismshade-depth-host PRIVATE "${CMAKE_BINARY_DIR}/generated")
   target_link_libraries(prismshade-depth-host PRIVATE d3d11 dxgi d3dcompiler)
   target_compile_features(prismshade-depth-host PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade-depth-host)
   foreach(control PrismShadeLoaderControl PrismShadeLoaderReject)
      add_library(${control} SHARED tests/MSLoaderControlRuntime.cpp)
      set_target_properties(${control} PROPERTIES PREFIX "")
      target_compile_features(${control} PRIVATE cxx_std_17)
      prismshade_windows_warnings(${control})
      if(MINGW)
         target_link_options(${control} PRIVATE -static)
      endif()
   endforeach()
   target_compile_definitions(PrismShadeLoaderReject PRIVATE PRISMSHADE_LOADER_REJECT)
   if(MINGW)
      target_link_options(prismshade-injector PRIVATE -municode -static)
      target_link_options(prismshade-depth PRIVATE -municode -static)
      target_link_options(prismshade-depth-host PRIVATE -municode -static)
      target_link_options(overlay PRIVATE -municode -static)
      target_link_options(injector PRIVATE -municode -static)
   endif()
   add_library(prismshade_minhook STATIC
      ../third_party/minhook/src/buffer.c ../third_party/minhook/src/hook.c
      ../third_party/minhook/src/trampoline.c ../third_party/minhook/src/hde/hde64.c)
   target_include_directories(prismshade_minhook PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/minhook/include")
   # Development-only: keeps the named-pipe publisher (thread + pipe + log file
   # inside the target) available for bench work.  Off in a shipped build, where
   # the bridge page is the only publisher.
   option(PRISMSHADE_ALLOW_PIPE_PUBLISHER "Compile the named-pipe publisher path (development only)." ON)
   add_library(PrismShadeRuntime SHARED runtime/MSWindowsRuntime.cpp runtime/MSRuntimeEffects.cpp
      bridge/MSDepthCapture.cpp
      bridge/MSDepthPublisher.cpp bridge/MSColorPublisher.cpp bridge/MSSharedDepth.cpp)
   target_link_libraries(PrismShadeRuntime PRIVATE prismshade_windows_transport prismshade_windows_pipe
      prismshade_minhook prismfx d3d11 dxgi)
   target_compile_features(PrismShadeRuntime PRIVATE cxx_std_17)
   if(PRISMSHADE_ALLOW_PIPE_PUBLISHER)
      target_compile_definitions(PrismShadeRuntime PRIVATE PRISMSHADE_ALLOW_PIPE_PUBLISHER)
   endif()
   set_target_properties(PrismShadeRuntime PROPERTIES PREFIX "")
   # /MD: heap goes to ucrtbase.dll which the target process already has loaded.
   # Without this the static CRT heap (_crtheap) is null at manual-map entry and
   # the first operator new crashes before any user code runs.
   # Must apply to every static lib that links into PrismShadeRuntime too.
   foreach(md_target PrismShadeRuntime PrismShadeDepthStub prismshade_windows_transport prismshade_windows_pipe prismshade_minhook
                     prismshade_control_pipe prismshade_overlay_window injector prismshade-injector)
      set_target_properties(${md_target} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
   endforeach()
   prismshade_windows_warnings(PrismShadeRuntime)
   prismshade_windows_harden(PrismShadeRuntime)
   if(PRISMSHADE_RUNTIME_DIAG)
      target_compile_definitions(PrismShadeRuntime PRIVATE PRISMSHADE_RUNTIME_DIAG)
   endif()
   if(MINGW)
      # -lmsvcrt before -static: redirect memchr/memcmp/longjmp/__intrinsic_setjmp
      # to msvcrt.dll (always present) instead of api-ms-win-crt-private-l1-1-0.dll
      # which is part of the VC++ redistributable and absent on bare Windows installs.
      target_link_options(PrismShadeRuntime PRIVATE -lmsvcrt -static)
   endif()
   # The PrismShade menu, loaded by the own engine inside the overlay process.
   # It compiles against the local compatibility API and ImGui headers only.
   # The vendored ImGui headers are system includes so first-party strict
   # warnings do not apply to upstream code.
   configure_file(addon/MSAddonVersion.rc.in "${CMAKE_BINARY_DIR}/generated/MSAddonVersion.rc" @ONLY)
   set(PRISMSHADE_BRAND_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/prismshade.ico")
   configure_file(controller/MSControllerIcon.rc.in "${CMAKE_BINARY_DIR}/generated/MSControllerIcon.rc" @ONLY)

   add_library(prismshade_imgui STATIC
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_draw.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_tables.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_widgets.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_impl_win32.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_impl_dx11.cpp"
   )
   target_include_directories(prismshade_imgui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking")
   target_link_libraries(prismshade_imgui PUBLIC d3d11 dxgi)
   target_compile_definitions(prismshade_imgui PUBLIC ImTextureID=ImU64)

   add_library(PrismShadeAddon SHARED addon/MSMenu.cpp addon/MSMenuShell.cpp addon/MSMenuTheme.cpp
      addon/MSCompat.cpp addon/MSMenuHost.cpp
      addon/MSWidgets.cpp addon/MSSystemStats.cpp "${CMAKE_BINARY_DIR}/generated/MSAddonVersion.rc")
   set_target_properties(PrismShadeAddon PROPERTIES PREFIX "" OUTPUT_NAME "PrismShade" SUFFIX ".addon")
   target_include_directories(PrismShadeAddon SYSTEM PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking")
   target_include_directories(PrismShadeAddon PRIVATE "${CMAKE_BINARY_DIR}/generated")
   # ole32 and uuid carry the Explorer file picker behind Import custom presets;
   # pdh, dxgi and advapi32 the Performance page's graphics, adapter and
   # processor readings.
   target_link_libraries(PrismShadeAddon PRIVATE prismshade_menu_model prismfx prismshade_imgui shell32 ole32 uuid pdh dxgi advapi32)
   target_compile_features(PrismShadeAddon PRIVATE cxx_std_17)
   prismshade_windows_warnings(PrismShadeAddon)
   prismshade_windows_harden(PrismShadeAddon)

   add_executable(prismshade_menu_host_test addon/tests/MSMenuHostTest.cpp)
   target_link_libraries(prismshade_menu_host_test PRIVATE prismfx d3d11)
   target_include_directories(prismshade_menu_host_test PRIVATE addon)
   target_compile_features(prismshade_menu_host_test PRIVATE cxx_std_17)
   add_test(NAME menu_host_offscreen COMMAND prismshade_menu_host_test $<TARGET_FILE:PrismShadeAddon>
            "${CMAKE_CURRENT_SOURCE_DIR}/../client/prismshade-shaders/Shaders")

   add_executable(prismshade_proxy_host_test proxy/tests/MSProxyHostTest.cpp)
   target_link_libraries(prismshade_proxy_host_test PRIVATE d3d11 dxgi)
   target_compile_features(prismshade_proxy_host_test PRIVATE cxx_std_17)
   add_test(NAME proxy_host_offscreen COMMAND prismshade_proxy_host_test $<TARGET_FILE:PrismShadeDxgiProxy>)

   add_executable(prismshade_proxy_effects_test proxy/tests/MSProxyEffectsTest.cpp proxy/MSProxyEffects.cpp)
   target_include_directories(prismshade_proxy_effects_test PRIVATE proxy addon)
   target_link_libraries(prismshade_proxy_effects_test PRIVATE prismfx d3d11 dxgi)
   target_compile_features(prismshade_proxy_effects_test PRIVATE cxx_std_17)
   add_test(NAME proxy_effects_offscreen COMMAND prismshade_proxy_effects_test $<TARGET_FILE:PrismShadeAddon>)

   add_executable(prismshade_runtime_host_test runtime/tests/MSRuntimeHostTest.cpp)
   target_link_libraries(prismshade_runtime_host_test PRIVATE d3d11 dxgi)
   target_compile_features(prismshade_runtime_host_test PRIVATE cxx_std_17)
   if(BUILD_TESTING AND PRISMSHADE_ALLOW_PIPE_PUBLISHER)
      # The runtime host test starts capture, and capture start needs the named-pipe
      # colour publisher; with PRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF it returns 73.
      # The host test's own main always returns 0 today (test-gaps audit), so this
      # registration makes its output visible but is not yet a real gate.
      add_dependencies(prismshade_runtime_host_test PrismShadeRuntime PrismShadeAddon)
      add_test(NAME prismshade_runtime_host
         COMMAND prismshade_runtime_host_test $<TARGET_FILE:PrismShadeRuntime> $<TARGET_FILE:PrismShadeAddon>)
      set_tests_properties(prismshade_runtime_host PROPERTIES TIMEOUT 120)
   endif()
   if(MSVC)
      target_compile_options(PrismShadeAddon PRIVATE /external:anglebrackets /external:W0 /wd4702)
   endif()
   if(MINGW)
      target_link_options(PrismShadeAddon PRIVATE -static)
      if(NOT CMAKE_HOST_WIN32)
         target_include_directories(PrismShadeAddon SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/case-sensitive-host")
      endif()
   endif()
   if(BUILD_TESTING)
      if(MINGW)
         find_package(Python3 REQUIRED COMPONENTS Interpreter)
         add_test(NAME prismshade_windows_capture_dispatch
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_capture_dispatch.py"
               --compiler "${CMAKE_CXX_COMPILER}" --nm "${CMAKE_NM}")
         set_tests_properties(prismshade_windows_capture_dispatch PROPERTIES TIMEOUT 60)
         # The encrypted string path: compile a fixture with generated data.  The
         # selftest wants a gcc-style CXX, so it is registered only here.
         add_test(NAME prismshade_msprotect_selftest
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/msprotect.py"
               --root "${CMAKE_CURRENT_SOURCE_DIR}/.." selftest)
         set_tests_properties(prismshade_msprotect_selftest PROPERTIES
            ENVIRONMENT "CXX=${CMAKE_CXX_COMPILER}" TIMEOUT 120)
      endif()
      add_executable(prismshade_fixture_shutdown_tests tests/MSFixtureShutdownTests.cpp)
      target_include_directories(prismshade_fixture_shutdown_tests PRIVATE "${CMAKE_BINARY_DIR}/generated")
      target_compile_features(prismshade_fixture_shutdown_tests PRIVATE cxx_std_17)
      prismshade_windows_warnings(prismshade_fixture_shutdown_tests)
      if(MINGW)
         target_link_options(prismshade_fixture_shutdown_tests PRIVATE -municode -static)
      endif()
      add_test(NAME prismshade_fixture_shutdown COMMAND prismshade_fixture_shutdown_tests)
      set_tests_properties(prismshade_fixture_shutdown PROPERTIES TIMEOUT 20)
      add_executable(prismshade_process_log_tests tests/MSProcessLogTests.cpp)
      target_compile_features(prismshade_process_log_tests PRIVATE cxx_std_17)
      prismshade_windows_warnings(prismshade_process_log_tests)
      if(MINGW)
         target_link_options(prismshade_process_log_tests PRIVATE -static)
      endif()
      add_test(NAME prismshade_process_log COMMAND prismshade_process_log_tests)
      add_executable(prismshade_overlay_window_tests tests/MSOverlayWindowTests.cpp)
      target_link_libraries(prismshade_overlay_window_tests PRIVATE prismshade_overlay_window)
      prismshade_windows_warnings(prismshade_overlay_window_tests)
      if(MINGW)
         target_link_options(prismshade_overlay_window_tests PRIVATE -static)
      endif()
      add_test(NAME prismshade_overlay_window COMMAND prismshade_overlay_window_tests)
      set_tests_properties(prismshade_overlay_window PROPERTIES TIMEOUT 15)
      add_test(NAME prismshade_windows_gpu_control COMMAND prismshade-depth-host --self-test)
      set_tests_properties(prismshade_windows_gpu_control PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
      add_test(NAME prismshade_windows_automatic_control COMMAND prismshade-depth-host --auto-self-test)
      set_tests_properties(prismshade_windows_automatic_control PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
      add_test(NAME prismshade_windows_observation_control COMMAND prismshade-depth-host --observe-self-test)
      set_tests_properties(prismshade_windows_observation_control PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
      add_test(NAME prismshade_windows_manual_control COMMAND prismshade-depth-host --manual-self-test)
      set_tests_properties(prismshade_windows_manual_control PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
      # Starts the runtime in this host, which needs the pipe colour publisher.
      if(PRISMSHADE_ALLOW_PIPE_PUBLISHER)
         add_test(NAME prismshade_windows_capture_preflight_control COMMAND prismshade-depth-host --capture-preflight-self-test)
         set_tests_properties(prismshade_windows_capture_preflight_control PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
      endif()
      add_test(NAME prismshade_windows_loader_control COMMAND prismshade-depth-host --loader-self-test)
      add_test(NAME prismshade_windows_restricted_loader_control COMMAND prismshade-depth-host --restricted-loader-self-test)
      set_tests_properties(prismshade_windows_loader_control prismshade_windows_restricted_loader_control
         PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
      # The overlay captures its own window through Windows.Graphics.Capture
      # and must read the preview pattern back from the frames (ADR 0038).
      add_test(NAME prismshade_windows_window_capture_control COMMAND overlay --capture-check)
      set_tests_properties(prismshade_windows_window_capture_control PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE
         LABELS gpu)
      # Host-owned colour ring: two real D3D11 devices, a named page and keyed
      # shared textures, with no client, swapchain or depth surface.
      add_executable(prismshade_color_ring_test tests/MSColorRingTest.cpp)
      target_compile_features(prismshade_color_ring_test PRIVATE cxx_std_17)
      target_link_libraries(prismshade_color_ring_test PRIVATE prismshade_overlay_render)
      prismshade_windows_warnings(prismshade_color_ring_test)
      add_test(NAME prismshade_color_ring COMMAND prismshade_color_ring_test)
      set_tests_properties(prismshade_color_ring PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)
      # Manual post-FX frame generation: shared client colour/depth pair ->
      # overlay raw pass -> real FX runtime -> processed frame, then idle reuse.
      add_executable(prismshade_overlay_manual_test tests/MSOverlayManualTest.cpp)
      target_compile_features(prismshade_overlay_manual_test PRIVATE cxx_std_17)
      target_link_libraries(prismshade_overlay_manual_test PRIVATE prismshade_overlay_render prismfx)
      prismshade_windows_warnings(prismshade_overlay_manual_test)
      add_test(NAME prismshade_overlay_manual COMMAND prismshade_overlay_manual_test)
      set_tests_properties(prismshade_overlay_manual PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)
      # D3D11 -> D3D12 interop presenter bridge (slice 1, passthrough): shared
      # textures + shared fences, flip-model swapchain, resize and teardown.
      add_executable(prismshade_interop_bridge_test tests/MSInteropBridgeTest.cpp)
      target_compile_features(prismshade_interop_bridge_test PRIVATE cxx_std_17)
      target_link_libraries(prismshade_interop_bridge_test PRIVATE prismshade_overlay_render)
      prismshade_windows_warnings(prismshade_interop_bridge_test)
      add_test(NAME prismshade_interop_bridge COMMAND prismshade_interop_bridge_test)
      set_tests_properties(prismshade_interop_bridge PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      # Hardware ray tracing (DXR): depth-reconstructed BLAS/TLAS, ray dispatch,
      # temporal history and readback on a DXR-capable D3D12 adapter.
      add_executable(prismshade_raytracing_d3d12_test tests/MSRayTracingD3D12Test.cpp)
      target_link_libraries(prismshade_raytracing_d3d12_test PRIVATE prismshade_overlay_render)
      target_compile_features(prismshade_raytracing_d3d12_test PRIVATE cxx_std_17)
      prismshade_windows_warnings(prismshade_raytracing_d3d12_test)
      add_test(NAME prismshade_hardware_raytracing COMMAND prismshade_raytracing_d3d12_test)
      set_tests_properties(prismshade_hardware_raytracing PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      add_executable(prismshade_neural_rendering_test tests/MSNeuralRenderingD3D12Test.cpp)
      target_link_libraries(prismshade_neural_rendering_test PRIVATE prismshade_overlay_render)
      target_compile_features(prismshade_neural_rendering_test PRIVATE cxx_std_17)
      prismshade_windows_warnings(prismshade_neural_rendering_test)
      add_test(NAME prismshade_neural_rendering COMMAND prismshade_neural_rendering_test)
      set_tests_properties(prismshade_neural_rendering PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      add_executable(prismshade_underui_raytracing_test tests/MSUnderUiRayTracingTest.cpp)
      target_link_libraries(prismshade_underui_raytracing_test PRIVATE prismshade_overlay_render)
      target_compile_features(prismshade_underui_raytracing_test PRIVATE cxx_std_17)
      prismshade_windows_warnings(prismshade_underui_raytracing_test)
      add_test(NAME prismshade_underui_raytracing COMMAND prismshade_underui_raytracing_test)
      set_tests_properties(prismshade_underui_raytracing PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      # Slice 2 CPU math: camera reprojection (reversed-Z infinite far, skybox
      # rotational rays) and camera history reset rules.
      add_executable(prismshade_motion_vectors_test tests/MSMotionVectorsTest.cpp)
      target_compile_features(prismshade_motion_vectors_test PRIVATE cxx_std_17)
      target_link_libraries(prismshade_motion_vectors_test PRIVATE prismshade_overlay_render)
      prismshade_windows_warnings(prismshade_motion_vectors_test)
      add_test(NAME prismshade_motion_vectors COMMAND prismshade_motion_vectors_test)
      set_tests_properties(prismshade_motion_vectors PROPERTIES TIMEOUT 15)
      # Slice 3: FrameGenMode parsing, Streamline sl::Constants matrix/scale
      # conversion, missing-DLL fallback, and live DLSS-G bring-up when staged.
      add_executable(prismshade_framegen_backend_test tests/MSFrameGenBackendTest.cpp)
      target_compile_features(prismshade_framegen_backend_test PRIVATE cxx_std_17)
      target_include_directories(prismshade_framegen_backend_test SYSTEM PRIVATE
         "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/streamline/include")
      target_link_libraries(prismshade_framegen_backend_test PRIVATE prismshade_overlay_render)
      prismshade_windows_warnings(prismshade_framegen_backend_test)
      add_test(NAME prismshade_framegen_backend COMMAND prismshade_framegen_backend_test)
      set_tests_properties(prismshade_framegen_backend PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)

      add_executable(prismshade_weather_system_test tests/MSWeatherSystemTest.cpp)
      target_compile_features(prismshade_weather_system_test PRIVATE cxx_std_17)
      target_link_libraries(prismshade_weather_system_test PRIVATE prismshade_overlay_render)
      prismshade_windows_warnings(prismshade_weather_system_test)
      add_test(NAME prismshade_weather_system COMMAND prismshade_weather_system_test)
      set_tests_properties(prismshade_weather_system PROPERTIES TIMEOUT 20 LABELS gpu)
      # Malformed-PE controls for the manual map: header bounds, the viewSize
      # clamps, the import walk, and the dump -> load round trip of the OM slots.
      add_executable(prismshade_loader_bounds_tests tests/MSLoaderBoundsTests.cpp
         loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSNtSyscall.cpp)
      target_compile_features(prismshade_loader_bounds_tests PRIVATE cxx_std_17)
      target_link_libraries(prismshade_loader_bounds_tests PRIVATE
         prismshade_windows_transport prismshade_windows_pipe d3d11 dxgi)
      prismshade_windows_warnings(prismshade_loader_bounds_tests)
      add_test(NAME prismshade_loader_bounds COMMAND prismshade_loader_bounds_tests)
      set_tests_properties(prismshade_loader_bounds PROPERTIES TIMEOUT 120)
   endif()
   foreach(target prismshade-injector prismshade-depth prismshade-depth-host PrismShadeRuntime overlay injector
      PrismShadeLoaderControl PrismShadeLoaderReject PrismShadeAddon PrismShadeDepthStub
      PrismShadeDxgiProxy prismshade-render)
      set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/artifacts")
      foreach(configuration DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
         set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY_${configuration} "${CMAKE_BINARY_DIR}/artifacts")
      endforeach()
   endforeach()
   configure_file(test-depth.ps1 "${CMAKE_BINARY_DIR}/artifacts/test-depth.ps1" COPYONLY)
endif()

if(BUILD_TESTING)
   find_package(Python3 REQUIRED COMPONENTS Interpreter)
   add_executable(prismshade_input_shortcut_tests tests/MSInputShortcutTests.cpp)
   target_compile_features(prismshade_input_shortcut_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_input_shortcut_tests)
   add_test(NAME prismshade_input_shortcut COMMAND prismshade_input_shortcut_tests)
   add_executable(prismshade_material_color_tests tests/MSMaterialColorTests.cpp)
   target_link_libraries(prismshade_material_color_tests PRIVATE prismshade_menu_model)
   prismshade_windows_warnings(prismshade_material_color_tests)
   add_test(NAME prismshade_material_color COMMAND prismshade_material_color_tests)
   # The renderer's resampler: pure arithmetic, so it is checked without a take.
   add_executable(prismshade_color_scale_tests tests/MSColorScaleTests.cpp render/MSColorScale.cpp)
   target_include_directories(prismshade_color_scale_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/render")
   target_compile_features(prismshade_color_scale_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_color_scale_tests)
   add_test(NAME prismshade_color_scale COMMAND prismshade_color_scale_tests)
   if(WIN32)
      # Offline renderer path regression: a real Recorder take under a folder
      # with spaces and non-ASCII characters, rendered by plain path and then
      # by \\?\ verbatim path into the same default rendered folder.
      add_executable(prismshade_render_path_tests tests/MSRenderPathTests.cpp overlay/MSRecorder.cpp)
      target_compile_features(prismshade_render_path_tests PRIVATE cxx_std_17)
      target_link_libraries(prismshade_render_path_tests PRIVATE prismshade_windows_transport
         mfplat mfreadwrite mfuuid ole32)
      prismshade_windows_warnings(prismshade_render_path_tests)
      add_test(NAME prismshade_render_paths COMMAND prismshade_render_path_tests $<TARGET_FILE:prismshade-render>)
      set_tests_properties(prismshade_render_paths PROPERTIES TIMEOUT 120)
   endif()
   # The recording depth codec: portable, no client needed, so it runs everywhere
   # this tree builds.
   add_executable(prismshade_depth_codec_tests tests/MSDepthCodecTests.cpp)
   target_include_directories(prismshade_depth_codec_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/transport")
   target_link_libraries(prismshade_depth_codec_tests PRIVATE prismshade_windows_transport)
   target_compile_features(prismshade_depth_codec_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_depth_codec_tests)
   add_test(NAME prismshade_depth_codec COMMAND prismshade_depth_codec_tests)
   add_executable(prismshade_loader_preflight_tests tests/MSLoaderPreflightTests.cpp)
   target_compile_features(prismshade_loader_preflight_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_loader_preflight_tests)
   if(MINGW)
      target_link_options(prismshade_loader_preflight_tests PRIVATE -static)
   endif()
   add_test(NAME prismshade_loader_preflight COMMAND prismshade_loader_preflight_tests)
   if(WIN32)
      add_test(NAME prismshade_windows_fixture_logging_control
         COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fixture_diagnostics.py" "$<TARGET_FILE:prismshade-depth-host>")
      set_tests_properties(prismshade_windows_fixture_logging_control PROPERTIES TIMEOUT 20)
   endif()
   add_executable(prismshade_windows_contract tests/MSWindowsFrameTests.cpp)
   target_link_libraries(prismshade_windows_contract PRIVATE prismshade_windows_transport)
   prismshade_windows_warnings(prismshade_windows_contract)
   add_test(NAME prismshade_windows_contract COMMAND prismshade_windows_contract)
   add_executable(prismshade_depth_packet_tests tests/MSDepthPacketTests.cpp)
   target_link_libraries(prismshade_depth_packet_tests PRIVATE prismshade_windows_transport)
   prismshade_windows_warnings(prismshade_depth_packet_tests)
   add_test(NAME prismshade_depth_packet COMMAND prismshade_depth_packet_tests)
   add_executable(prismshade_color_packet_tests tests/MSColorPacketTests.cpp)
   target_link_libraries(prismshade_color_packet_tests PRIVATE prismshade_windows_transport)
   prismshade_windows_warnings(prismshade_color_packet_tests)
   add_test(NAME prismshade_color_packet COMMAND prismshade_color_packet_tests)
   add_executable(prismshade_frame_pacer_tests tests/MSFramePacerTests.cpp)
   target_compile_features(prismshade_frame_pacer_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_frame_pacer_tests)
   if(MINGW)
      target_link_options(prismshade_frame_pacer_tests PRIVATE -static)
   endif()
   add_test(NAME prismshade_frame_pacer COMMAND prismshade_frame_pacer_tests)
   add_executable(prismshade_overlay_launch_tests tests/MSOverlayLaunchTests.cpp)
   target_compile_features(prismshade_overlay_launch_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_overlay_launch_tests)
   add_test(NAME prismshade_overlay_launch COMMAND prismshade_overlay_launch_tests)
   add_executable(prismshade_proxy_self_test tests/MSProxySelfTest.cpp proxy/MSProxyDepth.cpp)
   target_compile_features(prismshade_proxy_self_test PRIVATE cxx_std_17)
   target_link_libraries(prismshade_proxy_self_test PRIVATE d3d11 dxgi)
   prismshade_windows_warnings(prismshade_proxy_self_test)
   add_dependencies(prismshade_proxy_self_test PrismShadeDxgiProxy)
   add_test(NAME prismshade_proxy_self
      COMMAND prismshade_proxy_self_test $<TARGET_FILE:PrismShadeDxgiProxy>)
   set_tests_properties(prismshade_proxy_self PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
      SKIP_RETURN_CODE 3 LABELS gpu)
   add_executable(prismshade_sky_cluster_tests tests/MSSkyClusterTests.cpp proxy/MSSkyCluster.cpp)
   target_compile_features(prismshade_sky_cluster_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_sky_cluster_tests)
   add_test(NAME prismshade_sky_cluster COMMAND prismshade_sky_cluster_tests)
   add_executable(prismshade_capture_policy_tests tests/MSCapturePolicyTests.cpp)
   target_compile_features(prismshade_capture_policy_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_capture_policy_tests)
   add_test(NAME prismshade_capture_policy COMMAND prismshade_capture_policy_tests)
   add_executable(prismshade_control_tests tests/MSControlTests.cpp)
   target_compile_features(prismshade_control_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_control_tests)
   add_test(NAME prismshade_control COMMAND prismshade_control_tests)
   add_executable(prismshade_menu_model_tests tests/MSMenuModelTests.cpp)
   target_link_libraries(prismshade_menu_model_tests PRIVATE prismshade_menu_model)
   prismshade_windows_warnings(prismshade_menu_model_tests)
   if(MINGW)
      target_link_options(prismshade_menu_model_tests PRIVATE -static)
   endif()
   add_test(NAME prismshade_menu_model COMMAND prismshade_menu_model_tests)
   # The string-encryption primitive: the unprotected macro path and the
   # ChaCha20 core.  The encrypted path is msprotect.py's selftest (MinGW above).
   add_executable(prismshade_protect_tests tests/MSProtectTests.cpp)
   target_compile_features(prismshade_protect_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_protect_tests)
   add_test(NAME prismshade_protect COMMAND prismshade_protect_tests)
   # Bridge page layout: every named region against its neighbours, header-only.
   add_executable(prismshade_bridge_layout_tests tests/MSBridgeLayoutTests.cpp)
   target_compile_features(prismshade_bridge_layout_tests PRIVATE cxx_std_17)
   prismshade_windows_warnings(prismshade_bridge_layout_tests)
   add_test(NAME prismshade_bridge_layout COMMAND prismshade_bridge_layout_tests)
   add_test(NAME prismshade_windows_source_coverage
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_repository_coverage.py")
   add_test(NAME prismshade_windows_package
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_windows_package.py")
endif()

if(BUILD_TESTING)
   # CTest's default is 1500 s per entry.  A hung GUI/GPU fixture must not hold a
   # runner that long, so every test that did not set its own gets a bound.
   get_property(prismshade_registered_tests DIRECTORY PROPERTY TESTS)
   foreach(prismshade_test IN LISTS prismshade_registered_tests)
      get_test_property("${prismshade_test}" TIMEOUT prismshade_timeout)
      if(NOT prismshade_timeout)
         set_tests_properties("${prismshade_test}" PROPERTIES TIMEOUT 300)
      endif()
   endforeach()
endif()

