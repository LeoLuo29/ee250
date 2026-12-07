cmake_minimum_required(VERSION 3.21)
project(ips_visual LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets SerialPort Test)

# Project root (one level up): default location of config/ and eval/.
get_filename_component(IPS_PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# Non-GUI logic, shared by the app and the unit tests.
add_library(ips_core STATIC
    src/records.h        src/records.cpp
    src/roomconfig.h     src/roomconfig.cpp
    src/tracemodel.h     src/tracemodel.cpp
    src/calibration.h    src/calibration.cpp
    src/survey.h         src/survey.cpp
    src/viewtransform.h)
target_include_directories(ips_core PUBLIC src)
target_link_libraries(ips_core PUBLIC Qt6::Core)

# The visualizer: a plain executable (not a .app bundle) so it runs from the terminal.
add_executable(ips_visual
    src/main.cpp
    src/style.h
    src/sources.h        src/sources.cpp
    src/planeview.h      src/planeview.cpp
    src/zstripview.h     src/zstripview.cpp
    src/calibrationdialog.h src/calibrationdialog.cpp
    src/anchorsetupdialog.h src/anchorsetupdialog.cpp
    src/mainwindow.h     src/mainwindow.cpp)
target_compile_definitions(ips_visual PRIVATE IPS_PROJECT_ROOT="${IPS_PROJECT_ROOT}")
target_link_libraries(ips_visual PRIVATE ips_core Qt6::Gui Qt6::Widgets Qt6::SerialPort)

enable_testing()
add_executable(ips_visual_tests tests/test_core.cpp)
target_link_libraries(ips_visual_tests PRIVATE ips_core Qt6::Test)
target_compile_definitions(ips_visual_tests PRIVATE
    IPS_TEST_CONFIG="${IPS_PROJECT_ROOT}/config/anchors.json")
add_test(NAME ips_visual_tests COMMAND ips_visual_tests)

# The calibration window end to end (offscreen), running the real tools/calib.py.
add_executable(ips_visual_gui_tests tests/test_calibration_gui.cpp
    src/calibrationdialog.h src/calibrationdialog.cpp)
target_include_directories(ips_visual_gui_tests PRIVATE src)
target_link_libraries(ips_visual_gui_tests PRIVATE ips_core Qt6::Widgets Qt6::Test)
target_compile_definitions(ips_visual_gui_tests PRIVATE IPS_PROJECT_ROOT="${IPS_PROJECT_ROOT}")
add_test(NAME ips_visual_gui_tests COMMAND ips_visual_gui_tests)
set_tests_properties(ips_visual_gui_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# The anchor setup window end to end (offscreen): manual save, and the automatic
# survey on simulated recordings, running the real tools/survey.py.
add_executable(ips_visual_setup_tests tests/test_anchor_setup_gui.cpp
    src/calibrationdialog.h src/calibrationdialog.cpp
    src/anchorsetupdialog.h src/anchorsetupdialog.cpp)
target_include_directories(ips_visual_setup_tests PRIVATE src)
target_link_libraries(ips_visual_setup_tests PRIVATE ips_core Qt6::Widgets Qt6::Test)
target_compile_definitions(ips_visual_setup_tests PRIVATE IPS_PROJECT_ROOT="${IPS_PROJECT_ROOT}")
add_test(NAME ips_visual_setup_tests COMMAND ips_visual_setup_tests)
set_tests_properties(ips_visual_setup_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
