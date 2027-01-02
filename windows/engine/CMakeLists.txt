cmake_minimum_required(VERSION 3.28)

# The Direct3D 11 Dazed FX engine. This project is deliberately standalone:
# it builds and tests without the injector, the overlay or the launcher, so the
# engine can be exercised on its own while the host work continues.
project(DazedEngine LANGUAGES CXX)

# Standalone the engine owns its own testing switch; as a subdirectory the
# parent's BUILD_TESTING is already cached and this is a no-op.  Without it a
# release configure (BUILD_TESTING=OFF) still generated a green engine suite.
include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(DAZEDFX_THIRD_PARTY "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/reshadefx")

add_library(dazedfx STATIC
   MSEffectCompiler.cpp
   MSEffectIni.cpp
   MSEffectPatch.cpp
   MSEffectRuntime.cpp
   MSImage.cpp
   MSSteady.cpp
   "${DAZEDFX_THIRD_PARTY}/effect_lexer.cpp"
   "${DAZEDFX_THIRD_PARTY}/effect_expression.cpp"
   "${DAZEDFX_THIRD_PARTY}/effect_preprocessor.cpp"
   "${DAZEDFX_THIRD_PARTY}/effect_parser_exp.cpp"
   "${DAZEDFX_THIRD_PARTY}/effect_parser_stmt.cpp"
   "${DAZEDFX_THIRD_PARTY}/effect_symbol_table.cpp"
   "${DAZEDFX_THIRD_PARTY}/effect_codegen_hlsl.cpp"
   "${DAZEDFX_THIRD_PARTY}/effect_codegen_dxbc.cpp"
)

target_include_directories(dazedfx PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} "${DAZEDFX_THIRD_PARTY}")
target_include_directories(dazedfx PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/stb")

target_compile_definitions(dazedfx PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)

if(MSVC)
   # The third-party FX front end is warning-clean upstream, not under this
   # project's policy; only first-party code carries the strict flags.
   set_source_files_properties(
      "${DAZEDFX_THIRD_PARTY}/effect_lexer.cpp"
      "${DAZEDFX_THIRD_PARTY}/effect_expression.cpp"
      "${DAZEDFX_THIRD_PARTY}/effect_preprocessor.cpp"
      "${DAZEDFX_THIRD_PARTY}/effect_parser_exp.cpp"
      "${DAZEDFX_THIRD_PARTY}/effect_parser_stmt.cpp"
      "${DAZEDFX_THIRD_PARTY}/effect_symbol_table.cpp"
      "${DAZEDFX_THIRD_PARTY}/effect_codegen_hlsl.cpp"
      "${DAZEDFX_THIRD_PARTY}/effect_codegen_dxbc.cpp"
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

   target_compile_options(dazedfx PUBLIC /utf-8)
endif()

target_link_libraries(dazedfx PUBLIC d3dcompiler d3d11)

add_executable(dazedfx-compile tools/MSFxCompile.cpp)
target_link_libraries(dazedfx-compile PRIVATE dazedfx)
target_compile_options(dazedfx-compile PRIVATE /W4 /permissive-)

if(BUILD_TESTING)

add_executable(dazedfx-runtime-test tests/MSRuntimeTest.cpp)
target_link_libraries(dazedfx-runtime-test PRIVATE dazedfx)
target_compile_options(dazedfx-runtime-test PRIVATE /W4 /permissive-)

add_executable(dazedfx-alignment-test tests/MSAlignmentTest.cpp)
target_link_libraries(dazedfx-alignment-test PRIVATE dazedfx)
target_compile_options(dazedfx-alignment-test PRIVATE /W4 /permissive-)

add_executable(dazed_steady_test tests/MSSteadyTest.cpp)
target_link_libraries(dazed_steady_test PRIVATE dazedfx)
target_compile_options(dazed_steady_test PRIVATE /W4 /permissive-)

add_executable(dazedfx-raytracing-test tests/MSRayTracingTest.cpp)
target_link_libraries(dazedfx-raytracing-test PRIVATE dazedfx)
target_compile_options(dazedfx-raytracing-test PRIVATE /W4 /permissive-)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/runtime")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/raytracing")

add_test(
   NAME fx_compile_sample
   COMMAND dazedfx-compile
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/effects/sample.fx"
           --out "${CMAKE_CURRENT_BINARY_DIR}/test-output/sample"
   WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tests/effects"
)

add_test(
   NAME fx_runtime_offscreen
   COMMAND dazedfx-runtime-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/effects"
           "${CMAKE_CURRENT_SOURCE_DIR}/../../client/dazed-shaders/Shaders"
   WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/runtime"
)

add_test(
   NAME fx_alignment
   COMMAND dazedfx-alignment-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/alignment"
   WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/runtime"
)

add_test(NAME dazed_steady COMMAND dazed_steady_test)

add_test(
   NAME fx_raytracing
   COMMAND dazedfx-raytracing-test "${CMAKE_CURRENT_SOURCE_DIR}/../assets/dazed-shaders/Shaders"
   WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-output/raytracing"
)

set_tests_properties(fx_compile_sample fx_alignment PROPERTIES TIMEOUT 60)
set_tests_properties(fx_runtime_offscreen PROPERTIES TIMEOUT 300)
set_tests_properties(dazed_steady PROPERTIES TIMEOUT 120)
set_tests_properties(fx_raytracing PROPERTIES TIMEOUT 120)

endif()
