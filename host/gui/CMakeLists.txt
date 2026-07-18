cmake_minimum_required(VERSION 3.21)

project(limejig_gui VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Qt6 REQUIRED COMPONENTS Widgets LinguistTools)

add_executable(limejig-gui
    src/main.cpp
)

target_link_libraries(limejig-gui PRIVATE Qt6::Widgets)

set(qm_file "${CMAKE_CURRENT_BINARY_DIR}/limejig_zh_CN.qm")

add_custom_command(
    OUTPUT "${qm_file}"
    COMMAND Qt6::lrelease
    ARGS "${CMAKE_CURRENT_SOURCE_DIR}/translations/limejig_zh_CN.ts"
         -qm "${qm_file}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/translations/limejig_zh_CN.ts"
    VERBATIM
)

add_custom_target(limejig-gui-translations ALL DEPENDS "${qm_file}")
add_dependencies(limejig-gui limejig-gui-translations)

install(TARGETS limejig-gui RUNTIME DESTINATION bin)
install(FILES "${qm_file}" DESTINATION share/limejig/translations)
install(FILES limejig-gui.desktop DESTINATION share/applications)
