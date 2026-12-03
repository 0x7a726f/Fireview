cmake_minimum_required(VERSION 3.16)
project(Fireview VERSION 1.4.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(USE_CERN_ROOT "Compile with optional in-process native CERN ROOT (TFile/TTreeReader)" OFF)

if(USE_CERN_ROOT)
    find_package(ROOT REQUIRED COMPONENTS Core RIO Tree TreePlayer)
endif()

set(IMGUI_DIR  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
set(IMPLOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/implot")
set(MINIZ_DIR  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz")

set(FIREVIEW_SOURCES
    src/main.cpp
    src/itk_ui.cpp
    src/itk_core.cpp
    src/itk_native_root.cpp
    src/itk_pub_export.cpp
    "${MINIZ_DIR}/miniz.c"
    "${IMGUI_DIR}/imgui.cpp"
    "${IMGUI_DIR}/imgui_draw.cpp"
    "${IMGUI_DIR}/imgui_tables.cpp"
    "${IMGUI_DIR}/imgui_widgets.cpp"
    "${IMPLOT_DIR}/implot.cpp"
    "${IMPLOT_DIR}/implot_items.cpp"
)

if(WIN32)
    list(APPEND FIREVIEW_SOURCES
        src/itk_gpu_dx11.cpp
        "${IMGUI_DIR}/backends/imgui_impl_win32.cpp"
        "${IMGUI_DIR}/backends/imgui_impl_dx11.cpp"
        resources/fireview.rc
    )
    add_executable(Fireview WIN32 ${FIREVIEW_SOURCES})
    target_link_libraries(Fireview PRIVATE
        d3d11 dxgi d3dcompiler user32 gdi32 gdiplus ole32 comdlg32 shell32
    )
    if(MSVC)
        target_compile_options(Fireview PRIVATE /O2 /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS)
        set_target_properties(Fireview PROPERTIES LINK_FLAGS "/ENTRY:mainCRTStartup")
    else()
        target_compile_options(Fireview PRIVATE -O3 -Wall -Wextra)
    endif()
else()
    find_package(OpenGL REQUIRED)
    find_package(glfw3 REQUIRED)
    find_package(Threads REQUIRED)
    list(APPEND FIREVIEW_SOURCES
        "${IMGUI_DIR}/backends/imgui_impl_glfw.cpp"
        "${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp"
    )
    add_executable(Fireview ${FIREVIEW_SOURCES})
    target_link_libraries(Fireview PRIVATE OpenGL::GL glfw Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_options(Fireview PRIVATE -O3 -Wall -Wextra)
endif()

target_include_directories(Fireview PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${MINIZ_DIR}"
    "${IMGUI_DIR}"
    "${IMGUI_DIR}/backends"
    "${IMPLOT_DIR}"
)

target_compile_definitions(Fireview PRIVATE MINIZ_NO_ARCHIVE_APIS MINIZ_NO_STDIO)

if(USE_CERN_ROOT)
    target_compile_definitions(Fireview PRIVATE USE_CERN_ROOT=1)
    target_link_libraries(Fireview PRIVATE ROOT::Core ROOT::RIO ROOT::Tree ROOT::TreePlayer)
endif()
