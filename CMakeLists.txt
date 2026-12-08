cmake_minimum_required(VERSION 3.22)
project(androdesk LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_INCLUDE_CURRENT_DIR ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network DBus)
find_package(PkgConfig REQUIRED)
pkg_check_modules(X11XI REQUIRED xi x11)
# 解码设备端 H.264：ffmpeg 是唯一务实的选择（NVDEC/VAAPI/软解同一套 API）
pkg_check_modules(FFMPEG REQUIRED libavcodec libavutil libswscale)
# 拼音检索（开始菜单搜应用）：ICU 的 Han-Latin 转换，和 Android 侧同一思路
pkg_check_modules(ICU QUIET icu-uc icu-i18n)
# P1 起需要硬解纹理：先探测，缺失也不阻断 P0 编译
find_package(Qt6 QUIET COMPONENTS OpenGL OpenGLWidgets)

add_executable(androdesk
    src/main.cpp
    src/Ui.cpp
    src/Geometry.cpp
    src/Keys.cpp
    src/ProfileStore.cpp
    src/GuestWindow.cpp
    src/StartMenu.cpp
    src/StartMenuWindow.cpp
    src/SettingsPanel.cpp
    src/WmClass.cpp
    src/SystemMenuWatcher.cpp
    src/CinnamonMenuProbe.cpp
    src/Shell.cpp
    src/AdbBridge.cpp
    src/AppCatalog.cpp
    src/DeviceSession.cpp
    src/H264Decoder.cpp
    src/AppSearch.cpp
    src/LatencyStats.cpp
)

target_link_libraries(androdesk PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::DBus
    ${FFMPEG_LIBRARIES}
    ${X11XI_LIBRARIES}
)
target_include_directories(androdesk PRIVATE ${FFMPEG_INCLUDE_DIRS} ${X11XI_INCLUDE_DIRS})
target_link_directories(androdesk PRIVATE ${FFMPEG_LIBRARY_DIRECTORIES} ${X11XI_LIBRARY_DIRECTORIES})

if(ICU_FOUND)
    target_link_libraries(androdesk PRIVATE ${ICU_LIBRARIES})
    target_include_directories(androdesk PRIVATE ${ICU_INCLUDE_DIRS})
    target_compile_definitions(androdesk PRIVATE ANDRODESK_HAVE_ICU=1)
else()
    message(WARNING "没找到 ICU：开始菜单只能用字面匹配，拼音搜索不可用")
endif()

if(TARGET Qt6::OpenGLWidgets)
    target_link_libraries(androdesk PRIVATE Qt6::OpenGLWidgets Qt6::OpenGL)
    target_compile_definitions(androdesk PRIVATE ANDRODESK_HAVE_GL=1)
endif()

install(TARGETS androdesk RUNTIME DESTINATION bin)