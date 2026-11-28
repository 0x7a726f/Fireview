cmake_minimum_required(VERSION 3.12)
project(itk_pixel_engine LANGUAGES CXX)

# Standalone high-performance .itkbin analytics kernel (always built, C++14)
add_executable(itk_fast_stats
    itk_fast_stats.cpp
    itk_bin_format.h
)
target_compile_features(itk_fast_stats PRIVATE cxx_std_14)
if(MSVC)
    target_compile_options(itk_fast_stats PRIVATE /O2 /W4)
else()
    target_compile_options(itk_fast_stats PRIVATE -O3 -Wall -Wextra)
endif()
set_target_properties(itk_fast_stats PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
)

# Optional native CERN ROOT C++17 extractor (built automatically if ROOT is installed)
find_package(ROOT QUIET COMPONENTS Core RIO Tree TreePlayer)
if(ROOT_FOUND)
    message(STATUS "CERN ROOT found (${ROOT_VERSION}): building itk_root_extractor")
    add_executable(itk_root_extractor
        itk_root_extractor.cpp
        itk_bin_format.h
    )
    target_compile_features(itk_root_extractor PRIVATE cxx_std_17)
    if(MSVC)
        target_compile_options(itk_root_extractor PRIVATE /O2 /W4)
    else()
        target_compile_options(itk_root_extractor PRIVATE -O3 -Wall -Wextra)
    endif()
    target_link_libraries(itk_root_extractor PRIVATE
        ROOT::Core
        ROOT::RIO
        ROOT::Tree
        ROOT::TreePlayer
    )
    set_target_properties(itk_root_extractor PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )
else()
    message(STATUS "CERN ROOT not found: skipping itk_root_extractor (Python uproot fallback active)")
endif()
