add_executable(updater_test updater_test.cpp ${CMAKE_SOURCE_DIR}/src/app/Updater.cpp ${CMAKE_SOURCE_DIR}/src/app/Installer.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Autostart.cpp)
target_link_libraries(updater_test PRIVATE st_core)
# ST_APP_EXE: the app of this build tree. The running-instance checks start it with SHADETUBE_DATA_DIR, which only
# builds that know the variable honour: an older released exe (dist\*.zip) would use the user's real profile.
target_compile_definitions(updater_test PRIVATE ST_UPDATER_PROTOCOL_TEST=1
                                                ST_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
                                                ST_UPDATER_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
                                                ST_APP_EXE="$<TARGET_FILE:ShadeTube>")
add_dependencies(updater_test ShadeTube)

# Exercise the exact production updater library, with no protocol-test override.
add_executable(mywave_update_guard_test mywave_update_guard_test.cpp)
target_link_libraries(mywave_update_guard_test PRIVATE st_install)
target_compile_definitions(mywave_update_guard_test PRIVATE ST_MYWAVE_EXE="$<TARGET_FILE:ShadeTube>")
add_dependencies(mywave_update_guard_test ShadeTube)

target_sources(updater_test PRIVATE mywave_fixture.rc)
