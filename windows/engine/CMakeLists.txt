cmake_minimum_required(VERSION 3.28)

# The Direct3D 11 PrismShade FX engine. This project is deliberately standalone:
# it builds and tests without the injector, the overlay or the launcher, so the
# engine can be exercised on its own while the host work continues.
project(PrismEngine LANGUAGES CXX)

# Standalone the engine owns its own testing switch; as a subdirectory the
# parent's BUILD_TESTING is already cached and this is a no-op.  Without it a
# release configure (BUILD_TESTING=OFF) still generated a green engine suite.
include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(PRISMFX_THIRD_PARTY "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/reshadefx")

add_library(prismfx STATIC
   MSEffectCompiler.cpp
   MSEffectIni.cpp
   MSEffectPatch.cpp
   MSEffectRuntime.cpp
   MSImage.cpp
   MSSteady.cpp
   "${PRISMFX_THIRD_PARTY}/effect_lexer.cpp"
   "${PRISMFX_THIRD_PARTY}/effect_expression.cpp"
   "${PRISMFX_THIRD_PARTY}/effect_preprocessor.cpp"
   "${PRISMFX_THIRD_PARTY}/effect_parser_exp.cpp"
   "${PRISMFX_THIRD_PARTY}/effect_parser_stmt.cpp"
   "${PRISMFX_THIRD_PARTY}/effect_symbol_table.cpp"
   "${PRISMFX_THIRD_PARTY}/effect_codegen_hlsl.cpp"
   "${PRISMFX_THIRD_PARTY}/effect_codegen_dxbc.cpp"
)

target_include_directories(prismfx PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} "${PRISMFX_THIRD_PARTY}")
target_include_directories(prismfx PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/stb")

target_compile_definitions(prismfx PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)

if(MSVC)
   # The third-party FX front end is warning-clean upstream, not under this
   # project's policy; only first-party code carries the strict flags.
   set_source_files_properties(
      "${PRISMFX_THIRD_PARTY}/effect_lexer.cpp"
      "${PRISMFX_THIRD_PARTY}/effect_expression.cpp"
      "${PRISMFX_THIRD_PARTY}/effect_preprocessor.cpp"
      "${PRISMFX_THIRD_PARTY}/effect_parser_exp.cpp"
      "${PRISMFX_THIRD_PARTY}/effect_parser_stmt.cpp"
      "${PRISMFX_THIRD_PARTY}/effect_symbol_table.cpp"
      "${PRISMFX_THIRD_PARTY}/effect_codegen_hlsl.cpp"
      "${PRISMFX_THIRD_PARTY}/effect_codegen_dxbc.cpp"
      PROPERTIES COMPILE_OPTIONS "/utf-8"
   )

   set_source_files_properties(
      "${CMAKE_CURRENT_SOURCE_DIR}/MSEffectCompiler.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/MSEffectIni.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/MSEffectPatch.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/MSEffectRuntime.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/MSImage.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/MSSteady.cpp"
      PROPERTIES COMPILE_OPTIONS "/W4;/permissive-;/utf-8;/Zc:__cplusplus"
   )

   target_compile_options(prismfx PUBLIC /utf-8)
endif()

target_link_libraries(prismfx PUBLIC d3dcompiler d3d11)

add_executable(prismfx-compile tools/MSFxCompile.cpp)
target_link_libraries(prismfx-compile PRIVATE prismfx)
target_compile_options(prismfx-compile PRIVATE /W4 /permissive-)

if(BUILD_TESTING)

add_executable(prismfx-runtime-test tests/MSRuntimeTest.cpp)
target_link_libraries(prismfx-runtime-test PRIVATE prismfx)
target_compile_options(prismfx-runtime-test PRIVATE /W4 /permissive-)

add_executable(prismfx-alignment-test tests/MSAlignmentTest.cpp)
target_link_libraries(prismfx-alignment-test PRIVATE prismfx)
target_compile_options(prismfx-alignment-test PRIVATE /W4 /permissive-)

add_executable(prismshade_steady_test tests/MSSteadyTest.cpp)
target_link_libraries(prismshade_steady_test PRIVATE prismfx)
target_compile_options(prismshade_steady_test PRIVATE /W4 /permissive-)

add_executable(prismfx-raytracing-test tests/MSRayTracingTest.cpp)
target_link_libraries(prismfx-raytracing-test PRIVATE prismfx)
target_compile_options(prismfx-raytracing-test PRIVATE /W4 /permissive-)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/runtime")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/raytracing")

add_test(
   NAME fx_compile_sample
   COMMAND prismfx-compile
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/effects/sample.fx"
           --out "${CMAKE_CURRENT_BINARY_DIR}/test-output/sample"
   WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tests/effects"
)

add_test(
   NAME fx_runtime_offscreen
   COMMAND prismfx-runtime-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/effects"
           "${CMAKE_CURRENT_SOURCE_DIR}/../../client/prismshade-shaders/Shaders"
   WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/runtime"
)

add_test(
   NAME fx_alignment
   COMMAND prismfx-alignment-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/alignment"
   WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/runtime"
)

add_test(NAME prismshade_steady COMMAND prismshade_steady_test)

add_test(
   NAME fx_raytracing
   COMMAND prismfx-raytracing-test "${CMAKE_CURRENT_SOURCE_DIR}/../assets/prismshade-shaders/Shaders"
   WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/raytracing"
)

set_tests_properties(fx_compile_sample fx_alignment PROPERTIES TIMEOUT 60)
set_tests_properties(fx_runtime_offscreen PROPERTIES TIMEOUT 300)
set_tests_properties(prismshade_steady PROPERTIES TIMEOUT 120)
set_tests_properties(fx_raytracing PROPERTIES TIMEOUT 120)

endif()
