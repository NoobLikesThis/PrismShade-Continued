cmake_minimum_required(VERSION 3.28)
# RC builds the add-on's version resource.
project(DazedWindowsFoundation LANGUAGES CXX)

if(WIN32)
   enable_language(RC)
endif()

set(DAZED_ADDON_VERSION_MAJOR 0)
set(DAZED_ADDON_VERSION_MINOR 3)
set(DAZED_ADDON_VERSION_PATCH 0)
# Dynamic CRT for every target in this project.  Two reasons, both load-bearing:
#  - DazedRuntime is manual-mapped, so there is no CRT initialisation; the
#    static CRT heap (_crtheap) is null at entry and the first operator new dies.
#    /MD keeps the heap in ucrtbase.dll, which the target already has loaded.
#  - the static libs (transport, pipe, control_pipe, overlay_window) are compiled
#    into several executables, and a /MD lib next to /MT objects fails to link
#    with LNK2038 for every one of them.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

include(CTest)

# The Direct3D 11 Dazed FX engine. It builds on its own too; here it supplies
# the proxy and the menu with their runtime.
if(NOT TARGET dazedfx)
   add_subdirectory(engine)
endif()

set(DAZED_WINDOWS_OVERLAY_NAME "eurotrucks2.exe" CACHE STRING "Windows overlay executable filename")
option(DAZED_RUNTIME_DIAG "Write the raw runtime step log to C:\\Users\\Public\\ps_rt.log. Leave off for hardened builds." OFF)
# Release hardening (tools/harden/build.ps1 sets this): whole-program
# optimisation across every shipped target, no PDB, no incremental state.  /GL
# lets the linker inline across translation units, which removes the call
# structure and the per-function boundaries a reader recovers by inspecting the
# shipped image; the metadata pass that follows the build is pe_scrub.py.
option(DAZED_HARDENED "Build shipped targets with whole-program optimisation and no debug information." OFF)
# Build-time encryption of marked string and integer literals (tools/msprotect.py).
# Off for development: the macros expand to their arguments, so nothing changes.
# The spoofed distribution turns it on, which removes the configuration templates,
# pipe names and kit prose from .rdata.
option(DAZED_PROTECT "Encrypt marked string and integer literals at build time." OFF)
if(DAZED_PROTECT)
   find_package(Python3 REQUIRED COMPONENTS Interpreter)
   set(DAZED_PROTECT_OUTPUT "${CMAKE_BINARY_DIR}/generated/MSProtectData.h")
   execute_process(
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/msprotect.py"
              --root "${CMAKE_CURRENT_SOURCE_DIR}/.."
              generate --output "${DAZED_PROTECT_OUTPUT}"
      RESULT_VARIABLE protect_result)
   if(NOT protect_result EQUAL 0)
      message(FATAL_ERROR "msprotect generation failed")
   endif()
   include_directories("${CMAKE_BINARY_DIR}/generated")
   add_compile_definitions(MS_PROTECT_ENABLED=1)
endif()
set_property(CACHE DAZED_WINDOWS_OVERLAY_NAME PROPERTY STRINGS "overlay.exe" "eurotrucks2.exe")
if(NOT DAZED_WINDOWS_OVERLAY_NAME STREQUAL "overlay.exe"
   AND NOT DAZED_WINDOWS_OVERLAY_NAME STREQUAL "eurotrucks2.exe")
   message(FATAL_ERROR "The Windows overlay name must be overlay.exe or eurotrucks2.exe.")
endif()
set(nvidia_filename_experiment "false")
if(DAZED_WINDOWS_OVERLAY_NAME STREQUAL "eurotrucks2.exe")
   set(nvidia_filename_experiment "true")
endif()
configure_file(platform/MSWindowsHost.h.in "${CMAKE_BINARY_DIR}/generated/MSWindowsHost.h" @ONLY)
file(WRITE "${CMAKE_BINARY_DIR}/artifacts/windows-kit.json"
   "{\"overlay_executable\":\"${DAZED_WINDOWS_OVERLAY_NAME}\"}\n")

add_library(dazed_windows_transport STATIC transport/MSWindowsFrame.cpp transport/MSDepthPacket.cpp
   transport/MSDepthCodec.cpp transport/MSRecording.cpp)
target_link_libraries(dazed_windows_transport PUBLIC ntdll)
target_include_directories(dazed_windows_transport PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/transport")
target_compile_features(dazed_windows_transport PUBLIC cxx_std_17)
set_target_properties(dazed_windows_transport PROPERTIES CXX_EXTENSIONS OFF)

function(dazed_windows_warnings target)
   if(MSVC)
      target_compile_options(${target} PRIVATE /W4 /WX /permissive-)
   else()
      target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror)
   endif()
endfunction()

dazed_windows_warnings(dazed_windows_transport)

# The spoofed variant. Off for every normal build: these are the hooks a
# distribution image adds, and nothing in development should trip them. The
# builder in tools/build-spoofed.ps1 configures its own tree with this on.
option(DAZED_SPOOF "Build the spoofed variant: anti-debug, header wipe, scrubbed images" OFF)
if(DAZED_SPOOF)
   message(STATUS "Dazed: spoofed build")
   add_compile_definitions(DAZED_SPOOF=1)
endif()
add_library(dazed_spoof STATIC hardening/MSSpoof.cpp hardening/MSIntegrity.cpp)
if(DAZED_SPOOF)
   # End-to-end check of the guard: guard the binary, run it, patch .text, run it
   # again and expect the refusal. Built only in the spoofed tree.
   add_executable(dazed_spoof_selftest tests/MSSpoofSelfTest.cpp)
   target_link_libraries(dazed_spoof_selftest PRIVATE dazed_spoof)
   target_compile_features(dazed_spoof_selftest PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_spoof_selftest)
   if(BUILD_TESTING)
      # The guard is fail-closed now: an image without the build's guard trailer
      # refuses, so these only pass in a tree staged by tools/build-spoofed.ps1.
      add_test(NAME dazed_spoof_self COMMAND dazed_spoof_selftest)
      set_tests_properties(dazed_spoof_self PROPERTIES TIMEOUT 60)
      # The header wipe against the image's own exception directory: a throw
      # that has to unwind through a frame.  A terminate here is the finding.
      add_test(NAME dazed_spoof_guarded COMMAND dazed_spoof_selftest --guarded-thread)
      set_tests_properties(dazed_spoof_guarded PROPERTIES TIMEOUT 60)
   endif()
endif()
target_include_directories(dazed_spoof PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/hardening")
target_compile_features(dazed_spoof PUBLIC cxx_std_17)
dazed_windows_warnings(dazed_spoof)

# The menu's host-free parts: which effects are listed, which widget a
# uniform draws with, and the window preferences. Portable, so the unit tests
# run wherever the repository builds.
add_library(dazed_menu_model STATIC addon/MSMenuModel.cpp addon/MSMenuPrefs.cpp addon/MSEffectFiles.cpp addon/MSMaterialColor.cpp)
target_include_directories(dazed_menu_model PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/addon")
target_compile_features(dazed_menu_model PUBLIC cxx_std_17)
set_target_properties(dazed_menu_model PROPERTIES CXX_EXTENSIONS OFF)
dazed_windows_warnings(dazed_menu_model)

if(WIN32)
   enable_language(C)
   # Hardened release (tools/harden/build.ps1): /GL on every shipped target, /Gy
   # so unused COMDATs fold away, /LTCG at link, and no PDB at all.  Inlining
   # across translation units is what removes the per-function call structure a
   # reader would otherwise recover from the shipped image.
   function(dazed_windows_harden target)
      if(NOT DAZED_HARDENED OR NOT MSVC)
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
   set(DAZED_BUILD_ID "development" CACHE STRING "Build identifier written to process logs")
   add_compile_definitions(DAZED_BUILD_ID="${DAZED_BUILD_ID}")
   if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
      message(FATAL_ERROR "The Windows depth test requires an x64 build.")
   endif()
   add_library(dazed_windows_pipe STATIC transport/MSWindowsPipe.cpp)
   target_include_directories(dazed_windows_pipe PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/transport")
   target_compile_features(dazed_windows_pipe PUBLIC cxx_std_17)
   dazed_windows_warnings(dazed_windows_pipe)
   add_library(dazed_control_pipe STATIC controller/MSControlPipe.cpp)
   target_compile_features(dazed_control_pipe PUBLIC cxx_std_17)
   target_link_libraries(dazed_control_pipe PUBLIC dazed_windows_pipe advapi32)
   dazed_windows_warnings(dazed_control_pipe)
   add_library(dazed_overlay_window STATIC overlay/MSOverlayWindow.cpp)
   target_compile_features(dazed_overlay_window PUBLIC cxx_std_17)
   target_link_libraries(dazed_overlay_window PUBLIC user32 dwmapi)
   dazed_windows_warnings(dazed_overlay_window)
   add_executable(dazed-injector loaders/MSWindowsInjector.cpp loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSLoaderInject.cpp loaders/MSNtSyscall.cpp loaders/MSDebugHold.cpp external/MSExternalReader.cpp external/MSDepthRaster.cpp external/MSExternalDepth.cpp external/MSExternalScene.cpp proxy/MSProxyDepth.cpp)
   target_compile_features(dazed-injector PRIVATE cxx_std_17)
   target_link_libraries(dazed-injector PRIVATE dazed_windows_transport dazed_windows_pipe d3d11)
   dazed_windows_warnings(dazed-injector)

   # Same entry points without the requireAdministrator manifest: the runtime
   # injector only needs rights on a same-user client, and asking for elevation
   # makes a live test impossible from a normal desktop session.
   add_executable(dazed-injector-unelevated loaders/MSWindowsInjector.cpp loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSLoaderInject.cpp loaders/MSNtSyscall.cpp loaders/MSDebugHold.cpp external/MSExternalReader.cpp external/MSDepthRaster.cpp external/MSExternalDepth.cpp external/MSExternalScene.cpp proxy/MSProxyDepth.cpp)
   target_compile_features(dazed-injector-unelevated PRIVATE cxx_std_17)
   target_link_libraries(dazed-injector-unelevated PRIVATE dazed_windows_transport dazed_windows_pipe d3d11)
   dazed_windows_warnings(dazed-injector-unelevated)
   if(MSVC)
      target_link_options(dazed-injector-unelevated PRIVATE "/MANIFESTUAC:level='asInvoker'")
   endif()
   add_executable(injector WIN32 controller/MSWindowsController.cpp platform/MSLogCrypto.cpp loaders/MSWindowsInjector.cpp loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSLoaderInject.cpp loaders/MSNtSyscall.cpp external/MSExternalReader.cpp external/MSDepthRaster.cpp external/MSExternalDepth.cpp external/MSExternalScene.cpp proxy/MSProxyDepth.cpp "${CMAKE_BINARY_DIR}/generated/MSControllerIcon.rc")

   # Bring-up comparison probe: maps the runtime with the external mapper.
   # The probe needs the reference mapper, which is not part of this tree.  Build
   # it only where that source actually exists instead of pinning another
   # developer's disk into configure.
   set(DAZED_MAPPINGDLL_DIR "" CACHE PATH "Directory holding MappingDLL's Manual/mmap.cpp")
   if(DAZED_MAPPINGDLL_DIR AND EXISTS "${DAZED_MAPPINGDLL_DIR}/mmap.cpp")
      add_executable(ps_map_probe tests/MSMapProbe.cpp "${DAZED_MAPPINGDLL_DIR}/mmap.cpp")
      target_include_directories(ps_map_probe PRIVATE "${DAZED_MAPPINGDLL_DIR}")
   endif()
   target_compile_definitions(injector PRIVATE DAZED_CONTROLLER)
   target_compile_features(injector PRIVATE cxx_std_17)
   target_include_directories(injector PRIVATE "${CMAKE_BINARY_DIR}/generated")
   target_link_libraries(injector PRIVATE dazed_overlay_window dazed_control_pipe dazed_windows_transport dazed_windows_pipe dazed_spoof user32 shell32 advapi32)
   dazed_windows_warnings(injector)
   dazed_windows_harden(injector)
   # One log key per build. The controller seals the previous session's logs with
   # it and Dazed-LogView.exe is compiled with the same key, so a viewer
   # reads only its own build's logs.
   if(DEFINED DAZED_LOG_KEY_HEX AND NOT DAZED_LOG_KEY_HEX STREQUAL "")
      target_compile_definitions(injector PRIVATE DAZED_LOG_KEY_HEX="${DAZED_LOG_KEY_HEX}")
   endif()
   add_executable(dazed-logview WIN32 tools/MSLogView.cpp platform/MSLogCrypto.cpp)
   target_compile_features(dazed-logview PRIVATE cxx_std_17)
   target_link_libraries(dazed-logview PRIVATE comdlg32 user32)
   set_target_properties(dazed-logview PROPERTIES OUTPUT_NAME "Dazed-LogView")
   if(DEFINED DAZED_LOG_KEY_HEX AND NOT DAZED_LOG_KEY_HEX STREQUAL "")
      target_compile_definitions(dazed-logview PRIVATE DAZED_LOG_KEY_HEX="${DAZED_LOG_KEY_HEX}")
   endif()
   dazed_windows_warnings(dazed-logview)
   add_executable(dazed-logcrypt-test tests/MSLogCryptoTests.cpp platform/MSLogCrypto.cpp)
   target_compile_features(dazed-logcrypt-test PRIVATE cxx_std_17)
   target_compile_definitions(dazed-logcrypt-test PRIVATE DAZED_LOG_KEY_HEX="000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f")
   dazed_windows_warnings(dazed-logcrypt-test)
   add_test(NAME dazed_logcrypt COMMAND dazed-logcrypt-test)
   add_executable(dazed-depth overlay/MSDepthViewer.cpp)
   target_link_libraries(dazed-depth PRIVATE dazed_windows_transport dazed_windows_pipe gdi32 user32)
   dazed_windows_warnings(dazed-depth)
   add_library(dazed_overlay_render STATIC overlay/MSOverlayRender.cpp
      overlay/MSInteropPresenter.cpp overlay/MSFrameGenBackend.cpp
      overlay/MSRayTracing.cpp overlay/MSNeuralRendering.cpp overlay/MSWeatherSystem.cpp
      overlay/MSMotionVectors.cpp overlay/MSDepthProbe.cpp overlay/MSDepthSamples.cpp)
   target_include_directories(dazed_overlay_render PUBLIC
      "${CMAKE_BINARY_DIR}/generated")
   target_include_directories(dazed_overlay_render SYSTEM PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/streamline/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/fidelityfx/api/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/fidelityfx/framegeneration/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/fidelityfx/upscalers/include")
   target_link_libraries(dazed_overlay_render PUBLIC dazed_windows_transport
      d3d11 d3d12 dxgi d3dcompiler dwmapi windowscodecs ole32)
   dazed_windows_warnings(dazed_overlay_render)
   # The offline renderer: a take back through the chain without the game. Its own
   # process, because the overlay is a Present hook - decode, resample, encode is
   # what a render can honestly do.
   add_executable(dazed-render render/MSRendererMain.cpp render/MSColorScale.cpp
      render/MSOfflineInterp.cpp overlay/MSRecorder.cpp)
   target_compile_features(dazed-render PRIVATE cxx_std_17)
   target_include_directories(dazed-render PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/render"
      "${CMAKE_CURRENT_SOURCE_DIR}/engine")
   target_link_libraries(dazed-render PRIVATE dazed_windows_transport dazedfx
      d3d11 dxgi d3dcompiler mfplat mfreadwrite mfuuid ole32)
   dazed_windows_warnings(dazed-render)
   add_executable(overlay WIN32 overlay/MSWindowsOverlay.cpp overlay/MSOverlayFeed.cpp overlay/MSAnselPace.cpp overlay/MSWindowCapture.cpp
      overlay/MSDesktopCapture.cpp overlay/MSOverlayCapture.cpp overlay/MSOverlayVersion.rc overlay/MSRecorder.cpp)
   get_filename_component(overlay_name "${DAZED_WINDOWS_OVERLAY_NAME}" NAME_WE)
   set_target_properties(overlay PROPERTIES OUTPUT_NAME "${overlay_name}")
   target_include_directories(overlay PRIVATE "${CMAKE_BINARY_DIR}/generated")
   target_link_libraries(overlay PRIVATE dazed_overlay_render dazed_overlay_window dazed_control_pipe dazed_spoof user32 shell32 dwmapi winmm)
   dazed_windows_warnings(overlay)
   dazed_windows_harden(overlay)
   # These three read and write another process: the host needs a handle with
   # VM rights on the client, the controller drives it, the overlay draws over
   # it.  Asking in the manifest means they are elevated on every launch instead
   # of failing later with access-denied.  The launcher that starts them is a
   # separate Tauri binary and elevates itself before it spawns anything.
   if(MSVC)
      foreach(elevated_target dazed-injector injector overlay)
         target_link_options(${elevated_target} PRIVATE "/MANIFESTUAC:level='requireAdministrator'")
      endforeach()
   endif()
   # The dxgi.dll proxy: the only delivery route into the client that is not an
   # injector.  The loader maps it because of its name, and it forwards to the
   # system dxgi while sampling the depth surface at the sky pass.
   add_library(DazedDxgiProxy SHARED proxy/MSDxgiProxy.cpp proxy/MSProxyDepth.cpp
      proxy/MSProxyEffects.cpp proxy/MSSkyCluster.cpp proxy/dxgi.def)
   # A proxy must sit beside the executable it proxies, so the test and the kit
   # both point at the build tree's own copy.
   set_target_properties(DazedDxgiProxy PROPERTIES PREFIX "" OUTPUT_NAME "dxgi")
   target_compile_features(DazedDxgiProxy PRIVATE cxx_std_17)
   target_link_libraries(DazedDxgiProxy PRIVATE dazedfx d3d11 dxgi)
   # The overlay loads the engine from beside its executable as DazedEngine.dll.
   # The exports live in this build, so stage a copy under the name the overlay opens.
   add_custom_command(TARGET DazedDxgiProxy POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
         "$<TARGET_FILE:DazedDxgiProxy>"
         "$<TARGET_FILE_DIR:DazedDxgiProxy>/DazedEngine.dll"
      COMMENT "Staging DazedEngine.dll beside the overlay")
   dazed_windows_warnings(DazedDxgiProxy)
   # The producer image the mapper delivers.  Same hook code as the proxy, but
   # built with the static CRT and entered at ProducerMain: the dynamic-CRT build
   # died before its first trace line when it was mapped (the host logged
   # "entry-incomplete started=1 stage=3 control=lost"), because the CRT's own
   # initialiser runs before any of our code and the mapper needs our entry.
   add_library(DazedProducer SHARED proxy/MSProxyDepth.cpp
      proxy/MSSkyCluster.cpp proxy/MSProducerEntry.cpp
      ../third_party/minhook/src/hde/hde64.c)
   target_include_directories(DazedProducer PRIVATE ../third_party/minhook/src/hde)
   if(MSVC)
      # Vendored length decoder: its warnings are not this project's.
      set_source_files_properties(../third_party/minhook/src/hook.c
         ../third_party/minhook/src/buffer.c ../third_party/minhook/src/trampoline.c
         ../third_party/minhook/src/hde/hde64.c PROPERTIES COMPILE_OPTIONS "/W0")
   endif()
   set_target_properties(DazedProducer PROPERTIES PREFIX "" OUTPUT_NAME "DazedProducer")
   target_compile_features(DazedProducer PRIVATE cxx_std_17)
   target_link_libraries(DazedProducer PRIVATE d3d11 dxgi)
   if(MSVC)
      set_property(TARGET DazedProducer PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
      target_link_options(DazedProducer PRIVATE "/MANIFEST:NO" "/ENTRY:ProducerStartup")
      # /ENTRY drops the CRT's default libraries; the static runtime is
      # still what this image is built against.
      target_link_libraries(DazedProducer PRIVATE libcmt libvcruntime libucrt)
   endif()
   dazed_windows_warnings(DazedProducer)
   dazed_windows_harden(DazedProducer)
   # The internal producer the merge runs on: manual-mapped into the client,
   # no thread, no pipe, no code-page patch.  It writes the shared depth handle
   # into the bridge page the external host already reads.
   add_library(DazedDepthStub SHARED stub/MSDepthStub.cpp proxy/MSSkyCluster.cpp
      ../third_party/minhook/src/hde/hde64.c)
   target_include_directories(DazedDepthStub PRIVATE
      ../third_party/minhook/src/hde)
   if(MSVC)
      # Vendored length decoder: its warnings are not this project's, and the
      # project builds with warnings as errors.
      set_source_files_properties(../third_party/minhook/src/hde/hde64.c PROPERTIES
         COMPILE_OPTIONS "/W0")
   endif()
   # The file name is also the string the loader writes into the target and the
   # one an analyst reads out of the injector, so it carries no product name.
   set_target_properties(DazedDepthStub PROPERTIES PREFIX "" OUTPUT_NAME "graphics_cache")
   # The depth supervisor maps this image as DazedDepthStub.dll.  A second
   # copy under that name is emitted here so every kit step can copy it by name;
   # a kit that kept an older DazedDepthStub.dll is the failure that reads
   # as "depth refuses to work" - the old image publishes no bridge at all.
   add_custom_command(TARGET DazedDepthStub POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
         "$<TARGET_FILE:DazedDepthStub>"
         "$<TARGET_FILE_DIR:DazedDepthStub>/DazedDepthStub.dll"
      COMMENT "Emitting the stub under the name the depth supervisor maps")
   if(MSVC)
      # No embedded manifest in the mapped image.  The linker's default
      # asInvoker manifest is a .rsrc section that lands in the client's memory
      # and is a structural tell on its own (the YARA set in the current
      # Hyperion build carries mod_has_* / m-* rules aimed at exactly this).
      target_link_options(DazedDepthStub PRIVATE "/MANIFEST:NO")
      target_compile_options(DazedDepthStub PRIVATE /Os /GF)

# Hyperion's YARA pass only inspects executable allocations of 0xA000 bytes or
# more (learned from the reversals.space post).  The disguised section view
# makes each code section's pages private, so every code section must stay
# under 0xA000 bytes: keep read-only data out of .text and split the code
# between .text and .text2 (code_seg in MSDepthStub.cpp).
if (MSVC)
   target_link_options(DazedDepthStub PRIVATE /OPT:REF /OPT:ICF)
endif()

   endif()
   target_compile_features(DazedDepthStub PRIVATE cxx_std_17)
   target_link_libraries(DazedDepthStub PRIVATE d3d11 dxgi)
   dazed_windows_warnings(DazedDepthStub)
   add_executable(dazed_stub_self_test tests/MSStubSelfTest.cpp)
   target_compile_features(dazed_stub_self_test PRIVATE cxx_std_17)
   target_link_libraries(dazed_stub_self_test PRIVATE d3d11 dxgi)
   dazed_windows_warnings(dazed_stub_self_test)
   add_dependencies(dazed_stub_self_test DazedDepthStub)
   add_test(NAME dazed_stub_self
      COMMAND dazed_stub_self_test $<TARGET_FILE:DazedDepthStub>)
   set_tests_properties(dazed_stub_self PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
      SKIP_RETURN_CODE 3 LABELS gpu)
   # Cross-process survival bench: a disposable D3D11 target the mapper owns and
   # elevates nothing for, so the delivery path is exercised without the game.
   add_executable(dazed_depth_target tests/MSDepthTarget.cpp)
   target_compile_features(dazed_depth_target PRIVATE cxx_std_17)
   target_link_libraries(dazed_depth_target PRIVATE d3d11 dxgi d3dcompiler dbghelp)
   dazed_windows_warnings(dazed_depth_target)
   add_executable(dazed_map_bench tests/MSDepthMapTest.cpp loaders/MSManualMap.cpp
      loaders/MSTpDispatch.cpp loaders/MSNtSyscall.cpp)
   target_compile_features(dazed_map_bench PRIVATE cxx_std_17)
   target_link_libraries(dazed_map_bench PRIVATE dazed_windows_transport
      dazed_windows_pipe d3d11 dxgi)
   dazed_windows_warnings(dazed_map_bench)
   add_dependencies(dazed_map_bench DazedDepthStub dazed_depth_target)
   add_executable(dazed-depth-host tests/MSDepthHost.cpp)
   target_include_directories(dazed-depth-host PRIVATE "${CMAKE_BINARY_DIR}/generated")
   target_link_libraries(dazed-depth-host PRIVATE d3d11 dxgi d3dcompiler)
   target_compile_features(dazed-depth-host PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed-depth-host)
   foreach(control DazedLoaderControl DazedLoaderReject)
      add_library(${control} SHARED tests/MSLoaderControlRuntime.cpp)
      set_target_properties(${control} PROPERTIES PREFIX "")
      target_compile_features(${control} PRIVATE cxx_std_17)
      dazed_windows_warnings(${control})
      if(MINGW)
         target_link_options(${control} PRIVATE -static)
      endif()
   endforeach()
   target_compile_definitions(DazedLoaderReject PRIVATE DAZED_LOADER_REJECT)
   if(MINGW)
      target_link_options(dazed-injector PRIVATE -municode -static)
      target_link_options(dazed-depth PRIVATE -municode -static)
      target_link_options(dazed-depth-host PRIVATE -municode -static)
      target_link_options(overlay PRIVATE -municode -static)
      target_link_options(injector PRIVATE -municode -static)
   endif()
   add_library(dazed_minhook STATIC
      ../third_party/minhook/src/buffer.c ../third_party/minhook/src/hook.c
      ../third_party/minhook/src/trampoline.c ../third_party/minhook/src/hde/hde64.c)
   target_include_directories(dazed_minhook PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/minhook/include")
   # Development-only: keeps the named-pipe publisher (thread + pipe + log file
   # inside the target) available for bench work.  Off in a shipped build, where
   # the bridge page is the only publisher.
   option(DAZED_ALLOW_PIPE_PUBLISHER "Compile the named-pipe publisher path (development only)." ON)
   add_library(DazedRuntime SHARED runtime/MSWindowsRuntime.cpp runtime/MSRuntimeEffects.cpp
      bridge/MSDepthCapture.cpp
      bridge/MSDepthPublisher.cpp bridge/MSColorPublisher.cpp bridge/MSSharedDepth.cpp)
   target_link_libraries(DazedRuntime PRIVATE dazed_windows_transport dazed_windows_pipe
      dazed_minhook dazedfx d3d11 dxgi)
   target_compile_features(DazedRuntime PRIVATE cxx_std_17)
   if(DAZED_ALLOW_PIPE_PUBLISHER)
      target_compile_definitions(DazedRuntime PRIVATE DAZED_ALLOW_PIPE_PUBLISHER)
   endif()
   set_target_properties(DazedRuntime PROPERTIES PREFIX "")
   # /MD: heap goes to ucrtbase.dll which the target process already has loaded.
   # Without this the static CRT heap (_crtheap) is null at manual-map entry and
   # the first operator new crashes before any user code runs.
   # Must apply to every static lib that links into DazedRuntime too.
   foreach(md_target DazedRuntime DazedDepthStub dazed_windows_transport dazed_windows_pipe dazed_minhook
                     dazed_control_pipe dazed_overlay_window injector dazed-injector)
      set_target_properties(${md_target} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
   endforeach()
   dazed_windows_warnings(DazedRuntime)
   dazed_windows_harden(DazedRuntime)
   if(DAZED_RUNTIME_DIAG)
      target_compile_definitions(DazedRuntime PRIVATE DAZED_RUNTIME_DIAG)
   endif()
   if(MINGW)
      # -lmsvcrt before -static: redirect memchr/memcmp/longjmp/__intrinsic_setjmp
      # to msvcrt.dll (always present) instead of api-ms-win-crt-private-l1-1-0.dll
      # which is part of the VC++ redistributable and absent on bare Windows installs.
      target_link_options(DazedRuntime PRIVATE -lmsvcrt -static)
   endif()
   # The Dazed menu, loaded by the own engine inside the overlay process.
   # It compiles against the local compatibility API and ImGui headers only.
   # The vendored ImGui headers are system includes so first-party strict
   # warnings do not apply to upstream code.
   configure_file(addon/MSAddonVersion.rc.in "${CMAKE_BINARY_DIR}/generated/MSAddonVersion.rc" @ONLY)
   set(DAZED_BRAND_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/dazed.ico")
   configure_file(controller/MSControllerIcon.rc.in "${CMAKE_BINARY_DIR}/generated/MSControllerIcon.rc" @ONLY)

   add_library(dazed_imgui STATIC
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_draw.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_tables.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_widgets.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_impl_win32.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking/imgui_impl_dx11.cpp"
   )
   target_include_directories(dazed_imgui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking")
   target_link_libraries(dazed_imgui PUBLIC d3d11 dxgi)
   target_compile_definitions(dazed_imgui PUBLIC ImTextureID=ImU64)

   add_library(DazedAddon SHARED addon/MSMenu.cpp addon/MSMenuShell.cpp addon/MSMenuTheme.cpp
      addon/MSCompat.cpp addon/MSMenuHost.cpp
      addon/MSWidgets.cpp addon/MSSystemStats.cpp "${CMAKE_BINARY_DIR}/generated/MSAddonVersion.rc")
   set_target_properties(DazedAddon PROPERTIES PREFIX "" OUTPUT_NAME "Dazed" SUFFIX ".addon")
   target_include_directories(DazedAddon SYSTEM PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/imgui-docking")
   target_include_directories(DazedAddon PRIVATE "${CMAKE_BINARY_DIR}/generated")
   # ole32 and uuid carry the Explorer file picker behind Import custom presets;
   # pdh, dxgi and advapi32 the Performance page's graphics, adapter and
   # processor readings.
   target_link_libraries(DazedAddon PRIVATE dazed_menu_model dazedfx dazed_imgui shell32 ole32 uuid pdh dxgi advapi32)
   target_compile_features(DazedAddon PRIVATE cxx_std_17)
   dazed_windows_warnings(DazedAddon)
   dazed_windows_harden(DazedAddon)

   add_executable(dazed_menu_host_test addon/tests/MSMenuHostTest.cpp)
   target_link_libraries(dazed_menu_host_test PRIVATE dazedfx d3d11)
   target_include_directories(dazed_menu_host_test PRIVATE addon)
   target_compile_features(dazed_menu_host_test PRIVATE cxx_std_17)
   add_test(NAME menu_host_offscreen COMMAND dazed_menu_host_test $<TARGET_FILE:DazedAddon>
            "${CMAKE_CURRENT_SOURCE_DIR}/../client/dazed-shaders/Shaders")

   add_executable(dazed_proxy_host_test proxy/tests/MSProxyHostTest.cpp)
   target_link_libraries(dazed_proxy_host_test PRIVATE d3d11 dxgi)
   target_compile_features(dazed_proxy_host_test PRIVATE cxx_std_17)
   add_test(NAME proxy_host_offscreen COMMAND dazed_proxy_host_test $<TARGET_FILE:DazedDxgiProxy>)

   add_executable(dazed_proxy_effects_test proxy/tests/MSProxyEffectsTest.cpp proxy/MSProxyEffects.cpp)
   target_include_directories(dazed_proxy_effects_test PRIVATE proxy addon)
   target_link_libraries(dazed_proxy_effects_test PRIVATE dazedfx d3d11 dxgi)
   target_compile_features(dazed_proxy_effects_test PRIVATE cxx_std_17)
   add_test(NAME proxy_effects_offscreen COMMAND dazed_proxy_effects_test $<TARGET_FILE:DazedAddon>)

   add_executable(dazed_runtime_host_test runtime/tests/MSRuntimeHostTest.cpp)
   target_link_libraries(dazed_runtime_host_test PRIVATE d3d11 dxgi)
   target_compile_features(dazed_runtime_host_test PRIVATE cxx_std_17)
   if(BUILD_TESTING AND DAZED_ALLOW_PIPE_PUBLISHER)
      # The runtime host test starts capture, and capture start needs the named-pipe
      # colour publisher; with DAZED_ALLOW_PIPE_PUBLISHER=OFF it returns 73.
      # The host test's own main always returns 0 today (test-gaps audit), so this
      # registration makes its output visible but is not yet a real gate.
      add_dependencies(dazed_runtime_host_test DazedRuntime DazedAddon)
      add_test(NAME dazed_runtime_host
         COMMAND dazed_runtime_host_test $<TARGET_FILE:DazedRuntime> $<TARGET_FILE:DazedAddon>)
      set_tests_properties(dazed_runtime_host PROPERTIES TIMEOUT 120)
   endif()
   if(MSVC)
      target_compile_options(DazedAddon PRIVATE /external:anglebrackets /external:W0 /wd4702)
   endif()
   if(MINGW)
      target_link_options(DazedAddon PRIVATE -static)
      if(NOT CMAKE_HOST_WIN32)
         target_include_directories(DazedAddon SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/case-sensitive-host")
      endif()
   endif()
   if(BUILD_TESTING)
      if(MINGW)
         find_package(Python3 REQUIRED COMPONENTS Interpreter)
         add_test(NAME dazed_windows_capture_dispatch
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_capture_dispatch.py"
               --compiler "${CMAKE_CXX_COMPILER}" --nm "${CMAKE_NM}")
         set_tests_properties(dazed_windows_capture_dispatch PROPERTIES TIMEOUT 60)
         # The encrypted string path: compile a fixture with generated data.  The
         # selftest wants a gcc-style CXX, so it is registered only here.
         add_test(NAME dazed_msprotect_selftest
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/msprotect.py"
               --root "${CMAKE_CURRENT_SOURCE_DIR}/.." selftest)
         set_tests_properties(dazed_msprotect_selftest PROPERTIES
            ENVIRONMENT "CXX=${CMAKE_CXX_COMPILER}" TIMEOUT 120)
      endif()
      add_executable(dazed_fixture_shutdown_tests tests/MSFixtureShutdownTests.cpp)
      target_include_directories(dazed_fixture_shutdown_tests PRIVATE "${CMAKE_BINARY_DIR}/generated")
      target_compile_features(dazed_fixture_shutdown_tests PRIVATE cxx_std_17)
      dazed_windows_warnings(dazed_fixture_shutdown_tests)
      if(MINGW)
         target_link_options(dazed_fixture_shutdown_tests PRIVATE -municode -static)
      endif()
      add_test(NAME dazed_fixture_shutdown COMMAND dazed_fixture_shutdown_tests)
      set_tests_properties(dazed_fixture_shutdown PROPERTIES TIMEOUT 20)
      add_executable(dazed_process_log_tests tests/MSProcessLogTests.cpp)
      target_compile_features(dazed_process_log_tests PRIVATE cxx_std_17)
      dazed_windows_warnings(dazed_process_log_tests)
      if(MINGW)
         target_link_options(dazed_process_log_tests PRIVATE -static)
      endif()
      add_test(NAME dazed_process_log COMMAND dazed_process_log_tests)
      add_executable(dazed_overlay_window_tests tests/MSOverlayWindowTests.cpp)
      target_link_libraries(dazed_overlay_window_tests PRIVATE dazed_overlay_window)
      dazed_windows_warnings(dazed_overlay_window_tests)
      if(MINGW)
         target_link_options(dazed_overlay_window_tests PRIVATE -static)
      endif()
      add_test(NAME dazed_overlay_window COMMAND dazed_overlay_window_tests)
      set_tests_properties(dazed_overlay_window PROPERTIES TIMEOUT 15)
      add_test(NAME dazed_windows_gpu_control COMMAND dazed-depth-host --self-test)
      set_tests_properties(dazed_windows_gpu_control PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
      add_test(NAME dazed_windows_automatic_control COMMAND dazed-depth-host --auto-self-test)
      set_tests_properties(dazed_windows_automatic_control PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
      add_test(NAME dazed_windows_observation_control COMMAND dazed-depth-host --observe-self-test)
      set_tests_properties(dazed_windows_observation_control PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE)
      add_test(NAME dazed_windows_manual_control COMMAND dazed-depth-host --manual-self-test)
      set_tests_properties(dazed_windows_manual_control PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
      # Starts the runtime in this host, which needs the pipe colour publisher.
      if(DAZED_ALLOW_PIPE_PUBLISHER)
         add_test(NAME dazed_windows_capture_preflight_control COMMAND dazed-depth-host --capture-preflight-self-test)
         set_tests_properties(dazed_windows_capture_preflight_control PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE)
      endif()
      add_test(NAME dazed_windows_loader_control COMMAND dazed-depth-host --loader-self-test)
      add_test(NAME dazed_windows_restricted_loader_control COMMAND dazed-depth-host --restricted-loader-self-test)
      set_tests_properties(dazed_windows_loader_control dazed_windows_restricted_loader_control
         PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
      # The overlay captures its own window through Windows.Graphics.Capture
      # and must read the preview pattern back from the frames (ADR 0038).
      add_test(NAME dazed_windows_window_capture_control COMMAND overlay --capture-check)
      set_tests_properties(dazed_windows_window_capture_control PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE
         LABELS gpu)
      # Host-owned colour ring: two real D3D11 devices, a named page and keyed
      # shared textures, with no client, swapchain or depth surface.
      add_executable(dazed_color_ring_test tests/MSColorRingTest.cpp)
      target_compile_features(dazed_color_ring_test PRIVATE cxx_std_17)
      target_link_libraries(dazed_color_ring_test PRIVATE dazed_overlay_render)
      dazed_windows_warnings(dazed_color_ring_test)
      add_test(NAME dazed_color_ring COMMAND dazed_color_ring_test)
      set_tests_properties(dazed_color_ring PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)
      # Manual post-FX frame generation: shared client colour/depth pair ->
      # overlay raw pass -> real FX runtime -> processed frame, then idle reuse.
      add_executable(dazed_overlay_manual_test tests/MSOverlayManualTest.cpp)
      target_compile_features(dazed_overlay_manual_test PRIVATE cxx_std_17)
      target_link_libraries(dazed_overlay_manual_test PRIVATE dazed_overlay_render dazedfx)
      dazed_windows_warnings(dazed_overlay_manual_test)
      add_test(NAME dazed_overlay_manual COMMAND dazed_overlay_manual_test)
      set_tests_properties(dazed_overlay_manual PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)
      # D3D11 -> D3D12 interop presenter bridge (slice 1, passthrough): shared
      # textures + shared fences, flip-model swapchain, resize and teardown.
      add_executable(dazed_interop_bridge_test tests/MSInteropBridgeTest.cpp)
      target_compile_features(dazed_interop_bridge_test PRIVATE cxx_std_17)
      target_link_libraries(dazed_interop_bridge_test PRIVATE dazed_overlay_render)
      dazed_windows_warnings(dazed_interop_bridge_test)
      add_test(NAME dazed_interop_bridge COMMAND dazed_interop_bridge_test)
      set_tests_properties(dazed_interop_bridge PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      # Hardware ray tracing (DXR): depth-reconstructed BLAS/TLAS, ray dispatch,
      # temporal history and readback on a DXR-capable D3D12 adapter.
      add_executable(dazed_raytracing_d3d12_test tests/MSRayTracingD3D12Test.cpp)
      target_link_libraries(dazed_raytracing_d3d12_test PRIVATE dazed_overlay_render)
      target_compile_features(dazed_raytracing_d3d12_test PRIVATE cxx_std_17)
      dazed_windows_warnings(dazed_raytracing_d3d12_test)
      add_test(NAME dazed_hardware_raytracing COMMAND dazed_raytracing_d3d12_test)
      set_tests_properties(dazed_hardware_raytracing PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      add_executable(dazed_neural_rendering_test tests/MSNeuralRenderingD3D12Test.cpp)
      target_link_libraries(dazed_neural_rendering_test PRIVATE dazed_overlay_render)
      target_compile_features(dazed_neural_rendering_test PRIVATE cxx_std_17)
      dazed_windows_warnings(dazed_neural_rendering_test)
      add_test(NAME dazed_neural_rendering COMMAND dazed_neural_rendering_test)
      set_tests_properties(dazed_neural_rendering PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      add_executable(dazed_underui_raytracing_test tests/MSUnderUiRayTracingTest.cpp)
      target_link_libraries(dazed_underui_raytracing_test PRIVATE dazed_overlay_render)
      target_compile_features(dazed_underui_raytracing_test PRIVATE cxx_std_17)
      dazed_windows_warnings(dazed_underui_raytracing_test)
      add_test(NAME dazed_underui_raytracing COMMAND dazed_underui_raytracing_test)
      set_tests_properties(dazed_underui_raytracing PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
         SKIP_RETURN_CODE 3 LABELS gpu)
      # Slice 2 CPU math: camera reprojection (reversed-Z infinite far, skybox
      # rotational rays) and camera history reset rules.
      add_executable(dazed_motion_vectors_test tests/MSMotionVectorsTest.cpp)
      target_compile_features(dazed_motion_vectors_test PRIVATE cxx_std_17)
      target_link_libraries(dazed_motion_vectors_test PRIVATE dazed_overlay_render)
      dazed_windows_warnings(dazed_motion_vectors_test)
      add_test(NAME dazed_motion_vectors COMMAND dazed_motion_vectors_test)
      set_tests_properties(dazed_motion_vectors PROPERTIES TIMEOUT 15)
      # Slice 3: FrameGenMode parsing, Streamline sl::Constants matrix/scale
      # conversion, missing-DLL fallback, and live DLSS-G bring-up when staged.
      add_executable(dazed_framegen_backend_test tests/MSFrameGenBackendTest.cpp)
      target_compile_features(dazed_framegen_backend_test PRIVATE cxx_std_17)
      target_include_directories(dazed_framegen_backend_test SYSTEM PRIVATE
         "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/streamline/include")
      target_link_libraries(dazed_framegen_backend_test PRIVATE dazed_overlay_render)
      dazed_windows_warnings(dazed_framegen_backend_test)
      add_test(NAME dazed_framegen_backend COMMAND dazed_framegen_backend_test)
      set_tests_properties(dazed_framegen_backend PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)

      add_executable(dazed_weather_system_test tests/MSWeatherSystemTest.cpp)
      target_compile_features(dazed_weather_system_test PRIVATE cxx_std_17)
      target_link_libraries(dazed_weather_system_test PRIVATE dazed_overlay_render)
      dazed_windows_warnings(dazed_weather_system_test)
      add_test(NAME dazed_weather_system COMMAND dazed_weather_system_test)
      set_tests_properties(dazed_weather_system PROPERTIES TIMEOUT 20 LABELS gpu)
      # Malformed-PE controls for the manual map: header bounds, the viewSize
      # clamps, the import walk, and the dump -> load round trip of the OM slots.
      add_executable(dazed_loader_bounds_tests tests/MSLoaderBoundsTests.cpp
         loaders/MSManualMap.cpp loaders/MSTpDispatch.cpp loaders/MSNtSyscall.cpp)
      target_compile_features(dazed_loader_bounds_tests PRIVATE cxx_std_17)
      target_link_libraries(dazed_loader_bounds_tests PRIVATE
         dazed_windows_transport dazed_windows_pipe d3d11 dxgi)
      dazed_windows_warnings(dazed_loader_bounds_tests)
      add_test(NAME dazed_loader_bounds COMMAND dazed_loader_bounds_tests)
      set_tests_properties(dazed_loader_bounds PROPERTIES TIMEOUT 120)
   endif()
   foreach(target dazed-injector dazed-depth dazed-depth-host DazedRuntime overlay injector
      DazedLoaderControl DazedLoaderReject DazedAddon DazedDepthStub
      DazedDxgiProxy dazed-render)
      set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/artifacts")
      foreach(configuration DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
         set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY_${configuration} "${CMAKE_BINARY_DIR}/artifacts")
      endforeach()
   endforeach()
   configure_file(test-depth.ps1 "${CMAKE_BINARY_DIR}/artifacts/test-depth.ps1" COPYONLY)
endif()

if(BUILD_TESTING)
   find_package(Python3 REQUIRED COMPONENTS Interpreter)
   add_executable(dazed_input_shortcut_tests tests/MSInputShortcutTests.cpp)
   target_compile_features(dazed_input_shortcut_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_input_shortcut_tests)
   add_test(NAME dazed_input_shortcut COMMAND dazed_input_shortcut_tests)
   add_executable(dazed_material_color_tests tests/MSMaterialColorTests.cpp)
   target_link_libraries(dazed_material_color_tests PRIVATE dazed_menu_model)
   dazed_windows_warnings(dazed_material_color_tests)
   add_test(NAME dazed_material_color COMMAND dazed_material_color_tests)
   # The renderer's resampler: pure arithmetic, so it is checked without a take.
   add_executable(dazed_color_scale_tests tests/MSColorScaleTests.cpp render/MSColorScale.cpp)
   target_include_directories(dazed_color_scale_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/render")
   target_compile_features(dazed_color_scale_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_color_scale_tests)
   add_test(NAME dazed_color_scale COMMAND dazed_color_scale_tests)
   if(WIN32)
      # Offline renderer path regression: a real Recorder take under a folder
      # with spaces and non-ASCII characters, rendered by plain path and then
      # by \\?\ verbatim path into the same default rendered folder.
      add_executable(dazed_render_path_tests tests/MSRenderPathTests.cpp overlay/MSRecorder.cpp)
      target_compile_features(dazed_render_path_tests PRIVATE cxx_std_17)
      target_link_libraries(dazed_render_path_tests PRIVATE dazed_windows_transport
         mfplat mfreadwrite mfuuid ole32)
      dazed_windows_warnings(dazed_render_path_tests)
      add_test(NAME dazed_render_paths COMMAND dazed_render_path_tests $<TARGET_FILE:dazed-render>)
      set_tests_properties(dazed_render_paths PROPERTIES TIMEOUT 120)
   endif()
   # The recording depth codec: portable, no client needed, so it runs everywhere
   # this tree builds.
   add_executable(dazed_depth_codec_tests tests/MSDepthCodecTests.cpp)
   target_include_directories(dazed_depth_codec_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/transport")
   target_link_libraries(dazed_depth_codec_tests PRIVATE dazed_windows_transport)
   target_compile_features(dazed_depth_codec_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_depth_codec_tests)
   add_test(NAME dazed_depth_codec COMMAND dazed_depth_codec_tests)
   add_executable(dazed_loader_preflight_tests tests/MSLoaderPreflightTests.cpp)
   target_compile_features(dazed_loader_preflight_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_loader_preflight_tests)
   if(MINGW)
      target_link_options(dazed_loader_preflight_tests PRIVATE -static)
   endif()
   add_test(NAME dazed_loader_preflight COMMAND dazed_loader_preflight_tests)
   if(WIN32)
      add_test(NAME dazed_windows_fixture_logging_control
         COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fixture_diagnostics.py" "$<TARGET_FILE:dazed-depth-host>")
      set_tests_properties(dazed_windows_fixture_logging_control PROPERTIES TIMEOUT 20)
   endif()
   add_executable(dazed_windows_contract tests/MSWindowsFrameTests.cpp)
   target_link_libraries(dazed_windows_contract PRIVATE dazed_windows_transport)
   dazed_windows_warnings(dazed_windows_contract)
   add_test(NAME dazed_windows_contract COMMAND dazed_windows_contract)
   add_executable(dazed_depth_packet_tests tests/MSDepthPacketTests.cpp)
   target_link_libraries(dazed_depth_packet_tests PRIVATE dazed_windows_transport)
   dazed_windows_warnings(dazed_depth_packet_tests)
   add_test(NAME dazed_depth_packet COMMAND dazed_depth_packet_tests)
   add_executable(dazed_color_packet_tests tests/MSColorPacketTests.cpp)
   target_link_libraries(dazed_color_packet_tests PRIVATE dazed_windows_transport)
   dazed_windows_warnings(dazed_color_packet_tests)
   add_test(NAME dazed_color_packet COMMAND dazed_color_packet_tests)
   add_executable(dazed_frame_pacer_tests tests/MSFramePacerTests.cpp)
   target_compile_features(dazed_frame_pacer_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_frame_pacer_tests)
   if(MINGW)
      target_link_options(dazed_frame_pacer_tests PRIVATE -static)
   endif()
   add_test(NAME dazed_frame_pacer COMMAND dazed_frame_pacer_tests)
   add_executable(dazed_overlay_launch_tests tests/MSOverlayLaunchTests.cpp)
   target_compile_features(dazed_overlay_launch_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_overlay_launch_tests)
   add_test(NAME dazed_overlay_launch COMMAND dazed_overlay_launch_tests)
   add_executable(dazed_proxy_self_test tests/MSProxySelfTest.cpp proxy/MSProxyDepth.cpp)
   target_compile_features(dazed_proxy_self_test PRIVATE cxx_std_17)
   target_link_libraries(dazed_proxy_self_test PRIVATE d3d11 dxgi)
   dazed_windows_warnings(dazed_proxy_self_test)
   add_dependencies(dazed_proxy_self_test DazedDxgiProxy)
   add_test(NAME dazed_proxy_self
      COMMAND dazed_proxy_self_test $<TARGET_FILE:DazedDxgiProxy>)
   set_tests_properties(dazed_proxy_self PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE
      SKIP_RETURN_CODE 3 LABELS gpu)
   add_executable(dazed_sky_cluster_tests tests/MSSkyClusterTests.cpp proxy/MSSkyCluster.cpp)
   target_compile_features(dazed_sky_cluster_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_sky_cluster_tests)
   add_test(NAME dazed_sky_cluster COMMAND dazed_sky_cluster_tests)
   add_executable(dazed_capture_policy_tests tests/MSCapturePolicyTests.cpp)
   target_compile_features(dazed_capture_policy_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_capture_policy_tests)
   add_test(NAME dazed_capture_policy COMMAND dazed_capture_policy_tests)
   add_executable(dazed_control_tests tests/MSControlTests.cpp)
   target_compile_features(dazed_control_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_control_tests)
   add_test(NAME dazed_control COMMAND dazed_control_tests)
   add_executable(dazed_menu_model_tests tests/MSMenuModelTests.cpp)
   target_link_libraries(dazed_menu_model_tests PRIVATE dazed_menu_model)
   dazed_windows_warnings(dazed_menu_model_tests)
   if(MINGW)
      target_link_options(dazed_menu_model_tests PRIVATE -static)
   endif()
   add_test(NAME dazed_menu_model COMMAND dazed_menu_model_tests)
   # The string-encryption primitive: the unprotected macro path and the
   # ChaCha20 core.  The encrypted path is msprotect.py's selftest (MinGW above).
   add_executable(dazed_protect_tests tests/MSProtectTests.cpp)
   target_compile_features(dazed_protect_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_protect_tests)
   add_test(NAME dazed_protect COMMAND dazed_protect_tests)
   # Bridge page layout: every named region against its neighbours, header-only.
   add_executable(dazed_bridge_layout_tests tests/MSBridgeLayoutTests.cpp)
   target_compile_features(dazed_bridge_layout_tests PRIVATE cxx_std_17)
   dazed_windows_warnings(dazed_bridge_layout_tests)
   add_test(NAME dazed_bridge_layout COMMAND dazed_bridge_layout_tests)
   add_test(NAME dazed_windows_source_coverage
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_repository_coverage.py")
   add_test(NAME dazed_windows_package
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_windows_package.py")
endif()

if(BUILD_TESTING)
   # CTest's default is 1500 s per entry.  A hung GUI/GPU fixture must not hold a
   # runner that long, so every test that did not set its own gets a bound.
   get_property(dazed_registered_tests DIRECTORY PROPERTY TESTS)
   foreach(dazed_test IN LISTS dazed_registered_tests)
      get_test_property("${dazed_test}" TIMEOUT dazed_timeout)
      if(NOT dazed_timeout)
         set_tests_properties("${dazed_test}" PROPERTIES TIMEOUT 300)
      endif()
   endforeach()
endif()

