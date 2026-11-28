cmake_minimum_required(VERSION 3.16)
project(ITK_Masterboard VERSION 1.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(USE_CERN_ROOT "Compile with in-process native CERN ROOT (TFile/TTreeReader)" OFF)
option(BUILD_GUI "Build the Dear ImGui + ImPlot ITK_Masterboard GUI executable" ON)

if(USE_CERN_ROOT)
    find_package(ROOT REQUIRED COMPONENTS Core RIO Tree TreePlayer)
else()
    find_package(ROOT QUIET COMPONENTS Core RIO Tree TreePlayer)
endif()

# ============================================================================
# Core Native C++17 Empirical Analytics, Built-In ROOT Reader & mmap Library
# ============================================================================
add_library(itk_core STATIC
    src/itk_core.cpp
    src/itk_core.hpp
    src/itk_native_root.cpp
    src/itk_native_root.hpp
    src/itk_pub_export.cpp
    src/itk_pub_export.hpp
    third_party/miniz/miniz.c
    third_party/miniz/miniz.h
    engine/itk_bin_format.h
)
target_include_directories(itk_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/engine"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz"
)
if(WIN32)
    target_link_libraries(itk_core PUBLIC gdiplus ole32)
endif()
if(MSVC)
    target_compile_options(itk_core PRIVATE /O2 /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(itk_core PRIVATE -O3 -Wall -Wextra)
endif()

if(USE_CERN_ROOT)
    target_compile_definitions(itk_core PUBLIC USE_CERN_ROOT=1)
    target_link_libraries(itk_core PUBLIC
        ROOT::Core
        ROOT::RIO
        ROOT::Tree
        ROOT::TreePlayer
    )
endif()

# ============================================================================
# Headless Verification CLI (ITK_VerifyCLI) & Pure C++17 Unit Tests
# ============================================================================
add_executable(ITK_VerifyCLI
    src/itk_cli_verify.cpp
)
target_link_libraries(ITK_VerifyCLI PRIVATE itk_core)

add_executable(ITK_TestCore
    tests/verify_core.cpp
)
target_link_libraries(ITK_TestCore PRIVATE itk_core)

if(MSVC)
    target_compile_options(ITK_VerifyCLI PRIVATE /O2 /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS)
    target_compile_options(ITK_TestCore PRIVATE /O2 /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(ITK_VerifyCLI PRIVATE -O3 -Wall -Wextra)
    target_compile_options(ITK_TestCore PRIVATE -O3 -Wall -Wextra)
endif()

# ============================================================================
# Native Desktop Masterboard GUI (Dear ImGui + ImPlot)
# ============================================================================
if(BUILD_GUI AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/itk_ui.cpp")
    set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
    set(IMPLOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/implot")

    set(GUI_SOURCES
        src/main.cpp
        src/itk_ui.cpp
        "${IMGUI_DIR}/imgui.cpp"
        "${IMGUI_DIR}/imgui_draw.cpp"
        "${IMGUI_DIR}/imgui_tables.cpp"
        "${IMGUI_DIR}/imgui_widgets.cpp"
        "${IMPLOT_DIR}/implot.cpp"
        "${IMPLOT_DIR}/implot_items.cpp"
    )

    if(WIN32)
        list(APPEND GUI_SOURCES
            "${IMGUI_DIR}/backends/imgui_impl_win32.cpp"
            "${IMGUI_DIR}/backends/imgui_impl_dx11.cpp"
        )
        add_executable(ITK_Masterboard WIN32 ${GUI_SOURCES})
        target_link_libraries(ITK_Masterboard PRIVATE
            itk_core
            d3d11
            dxgi
            d3dcompiler
            user32
            gdi32
            comdlg32
            shell32
        )
        if(MSVC)
            target_compile_options(ITK_Masterboard PRIVATE /O2 /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS)
            set_target_properties(ITK_Masterboard PROPERTIES
                LINK_FLAGS "/ENTRY:mainCRTStartup"
            )
        else()
            target_compile_options(ITK_Masterboard PRIVATE -O3 -Wall -Wextra)
        endif()
    else()
        find_package(OpenGL REQUIRED)
        find_package(glfw3 REQUIRED)
        list(APPEND GUI_SOURCES
            "${IMGUI_DIR}/backends/imgui_impl_glfw.cpp"
            "${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp"
        )
        add_executable(ITK_Masterboard ${GUI_SOURCES})
        target_link_libraries(ITK_Masterboard PRIVATE
            itk_core
            OpenGL::GL
            glfw
            ${CMAKE_DL_LIBS}
        )
        target_compile_options(ITK_Masterboard PRIVATE -O3 -Wall -Wextra)
    endif()

    target_include_directories(ITK_Masterboard PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/engine"
        "${IMGUI_DIR}"
        "${IMGUI_DIR}/backends"
        "${IMPLOT_DIR}"
    )
endif()

# ============================================================================
# Optional External Native CERN ROOT Extractor (itk_root_extractor)
# ============================================================================
if(ROOT_FOUND)
    message(STATUS "CERN ROOT ${ROOT_VERSION} detected: configuring itk_root_extractor")
    add_executable(itk_root_extractor
        engine/itk_root_extractor.cpp
        engine/itk_bin_format.h
    )
    target_include_directories(itk_root_extractor PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/engine"
    )
    target_link_libraries(itk_root_extractor PRIVATE
        ROOT::Core
        ROOT::RIO
        ROOT::Tree
        ROOT::TreePlayer
    )
    if(MSVC)
        target_compile_options(itk_root_extractor PRIVATE /O2 /EHsc /W3)
    else()
        target_compile_options(itk_root_extractor PRIVATE -O3 -Wall -Wextra)
    endif()
    set_target_properties(itk_root_extractor PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/engine"
    )
else()
    message(STATUS "CERN ROOT not found: itk_root_extractor skipped (runtime cache builder active)")
endif()
