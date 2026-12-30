cmake_minimum_required(VERSION 3.16)
project(mcj LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

add_executable(mcj
  src/main.cpp
  src/common/util.cpp
  src/common/sha1.cpp
  src/classpath/zip_reader.cpp
  src/classpath/class_reader.cpp
  src/classpath/classpath.cpp
  src/java/lexer.cpp
  src/java/parser.cpp
  src/java/sema.cpp
  src/java/codegen.cpp
  src/dex/dex_writer.cpp
  src/dex/class_to_dex.cpp
  src/kotlin/kt_frontend.cpp
  src/kotlin/kotlin_runner.cpp
  src/android/mcj_toml.cpp
  src/android/maven_resolver.cpp
  src/android/android_packager.cpp
  src/android/project_builder.cpp
  src/android/test_runner.cpp
  src/android/lint_runner.cpp
  src/native/aot_loader.cpp
  src/native/aot_dispatch.cpp
  src/native/aot_indy.cpp
  src/native/aot_bytecode.cpp
  src/native/aot_llvm_bc.cpp
  src/native/aot_llvm_meta.cpp
  src/native/aot_compiler.cpp
)

target_include_directories(mcj PRIVATE src)
target_link_libraries(mcj PRIVATE ZLIB::ZLIB Threads::Threads)
target_compile_options(mcj PRIVATE
  -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
  $<$<CONFIG:Release>:-O3 -march=native -DNDEBUG>
  $<$<CONFIG:Debug>:-O0 -g>
)
