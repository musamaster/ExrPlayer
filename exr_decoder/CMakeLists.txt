cmake_minimum_required(VERSION 3.25)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(ExrDecoder LANGUAGES C CXX)
endif()

option(EXR_DECODER_ENABLE_CUDA "Build the CUDA DWAB decoder" ON)
set(EXR_DECODER_OPENEXR_SOURCE_DIR "" CACHE PATH "Source checkout matching the installed OpenEXR package")

if(EXR_DECODER_ENABLE_CUDA AND NOT CMAKE_CUDA_COMPILER_LOADED)
  if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    message(FATAL_ERROR "Enable CUDA in the parent project before adding exr_decoder.")
  endif()
  enable_language(CUDA)
endif()

add_library(exr_decoder STATIC)
add_library(exr_decoder::exr_decoder ALIAS exr_decoder)
target_include_directories(exr_decoder PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(exr_decoder PUBLIC cxx_std_17)

if(NOT EXR_DECODER_ENABLE_CUDA)
  target_sources(exr_decoder PRIVATE src/cuda_dwab_decoder_stub.cpp)
  return()
endif()

find_package(CUDAToolkit REQUIRED)
find_package(OpenEXR 3.4 CONFIG REQUIRED)
find_package(libdeflate CONFIG REQUIRED)
find_package(Threads REQUIRED)

set(exr_core_dir "${EXR_DECODER_OPENEXR_SOURCE_DIR}/src/lib/OpenEXRCore")
if(NOT EXISTS "${exr_core_dir}/internal_huf.h" OR NOT EXISTS "${exr_core_dir}/internal_huf.c")
  message(FATAL_ERROR "Set EXR_DECODER_OPENEXR_SOURCE_DIR to the source checkout matching OpenEXR ${OpenEXR_VERSION}. The decoder uses its private Huffman helpers.")
endif()

if(TARGET libdeflate::libdeflate_shared)
  set(exr_decoder_deflate libdeflate::libdeflate_shared)
else()
  set(exr_decoder_deflate libdeflate::libdeflate_static)
endif()

target_sources(exr_decoder PRIVATE src/cuda_dwab_decoder.cu)
target_include_directories(exr_decoder PRIVATE "${exr_core_dir}")
target_compile_definitions(exr_decoder PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(exr_decoder PRIVATE
  CUDA::cudart
  OpenEXR::OpenEXRCore
  ${exr_decoder_deflate}
  Threads::Threads
)
set_target_properties(exr_decoder PROPERTIES CUDA_STANDARD 17 CUDA_STANDARD_REQUIRED ON)
target_compile_options(exr_decoder PRIVATE $<$<COMPILE_LANG_AND_ID:CUDA,NVIDIA>:--allow-unsupported-compiler>)

# Static OpenEXRCore already contains these helpers. Its shared build keeps
# them private, so compile the same Huffman implementation into the decoder.
get_target_property(exr_core_type OpenEXR::OpenEXRCore TYPE)
if(NOT exr_core_type STREQUAL "STATIC_LIBRARY")
  target_sources(exr_decoder PRIVATE "${exr_core_dir}/internal_huf.c" src/huffman_memory.c)
endif()
