set(CMAKE_AUTOMOC ON)

add_library(ps5v_frontend STATIC
    Theme.h Theme.cpp
    Widgets.h Widgets.cpp
    EmulatorBridge.h EmulatorBridge.cpp
    SettingsDialog.h SettingsDialog.cpp
    MainWindow.h MainWindow.cpp
    pages/Pages.h
    pages/DashboardPage.cpp
    pages/LibraryPage.cpp
    pages/DisplayPage.cpp
    pages/DiagnosticsPage.cpp
    pages/PerformancePage.cpp
    pages/LogPage.cpp
    pages/InfoPages.cpp
    pages/HardwarePage.cpp
    pages/X86AnalysisPage.cpp)
target_link_libraries(ps5v_frontend PUBLIC
    ps5v_storage ps5v_input ps5v_graphics_qt ps5v_profile ps5v_x86 Qt6::Widgets)
ps5v_set_warnings(ps5v_frontend)

add_executable(PS5Virtual WIN32 ${CMAKE_SOURCE_DIR}/src/app/main_gui.cpp)
target_link_libraries(PS5Virtual PRIVATE ps5v_frontend)
ps5v_set_warnings(PS5Virtual)
ps5v_copy_homebrew(PS5Virtual)

if(WIN32)
    # Copies the Qt runtime next to PS5Virtual.exe after each build so it can be
    # launched directly from the build tree (VS Code, Explorer).
    get_target_property(_qmake Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(_qtbin "${_qmake}" DIRECTORY)
    find_program(PS5V_WINDEPLOYQT windeployqt HINTS "${_qtbin}")
    if(PS5V_WINDEPLOYQT)
        add_custom_command(TARGET PS5Virtual POST_BUILD
            COMMAND "${PS5V_WINDEPLOYQT}" --no-translations --no-system-d3d-compiler --no-opengl-sw
                    "$<TARGET_FILE:PS5Virtual>"
            COMMENT "windeployqt : copie des DLL Qt"
            VERBATIM)
    else()
        message(WARNING "windeployqt introuvable : ajoutez le dossier bin de Qt au PATH pour lancer PS5Virtual.exe")
    endif()
endif()
