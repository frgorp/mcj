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
  src/dex/dex_reader.cpp
  src/dex/class_to_dex.cpp
  src/kotlin/kotlin_runner.cpp
  src/android/mcj_toml.cpp
  src/android/maven_resolver.cpp
  src/android/android_packager.cpp
  src/android/project_builder.cpp
  src/android/test_runner.cpp
  src/android/lint_runner.cpp
  src/native/aot_loader.cpp
  src/native/aot_verifier.cpp
  src/native/aot_dispatch.cpp
  src/native/aot_indy.cpp
  src/native/aot_llvm_bc.cpp
  src/native/aot_llvm_meta.cpp
  src/native/aot_plugin.cpp
  src/native/aot_compiler.cpp
)

# Optional host-side digest support for sealed multi-JAR plugin baking.
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
  target_link_libraries(mcj PRIVATE OpenSSL::Crypto)
  target_compile_definitions(mcj PRIVATE MCJ_HAS_OPENSSL=1)
endif()

target_include_directories(mcj PRIVATE src)
target_link_libraries(mcj PRIVATE ZLIB::ZLIB Threads::Threads)
target_compile_options(mcj PRIVATE
  -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
  $<$<CONFIG:Release>:-O3 -march=native -DNDEBUG>
  $<$<CONFIG:Debug>:-O0 -g>
)

# mcj-nos: "New Old Stock" / N2O. Linux x86-64 kernel and glibc ABIs only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64")
  add_executable(mcj-nos src/nos/main.cpp src/nos/checkpoint.cpp src/nos/blob.cpp src/nos/pool.cpp)
  target_compile_options(mcj-nos PRIVATE -Wall -Wextra)
  # The restorer runs after libc and the original executable are unmapped.
  set_source_files_properties(src/nos/blob.cpp PROPERTIES COMPILE_OPTIONS
    "-O2;-ffreestanding;-fPIC;-fno-stack-protector;-fno-builtin;-fno-exceptions;-fno-rtti;-fno-lto;-fno-sanitize=all;-mgeneral-regs-only")
  set(nos_script "${CMAKE_CURRENT_SOURCE_DIR}/src/nos/blob.ld")
  target_link_options(mcj-nos PRIVATE "-Wl,-T,${nos_script}")
  set_property(TARGET mcj-nos APPEND PROPERTY LINK_DEPENDS "${nos_script}")
endif()
