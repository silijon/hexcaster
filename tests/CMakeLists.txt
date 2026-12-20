# --- hexcaster_tests ---
# No external test framework -- plain main() with assertions.

add_executable(hexcaster_tests
  test_passthrough.cpp
)

target_link_libraries(hexcaster_tests
  PRIVATE
    hexcaster_pipeline
    hexcaster_params
)

add_test(NAME passthrough COMMAND hexcaster_tests)

add_executable(hexcaster_input_gain_tests test_input_gain.cpp)
target_link_libraries(hexcaster_input_gain_tests
  PRIVATE hexcaster_params NeuralAudio)
add_test(NAME input_gain_calibration COMMAND hexcaster_input_gain_tests)

# Header-only realtime observation helpers from the standalone host.
# No ALSA dependency, so these run on any development machine. DriftMonitor
# owns a thread, so Threads is needed even though the tests never start it.
find_package(Threads REQUIRED)

add_executable(hexcaster_engine_stats_tests test_engine_stats.cpp)
target_include_directories(hexcaster_engine_stats_tests
  PRIVATE ${CMAKE_SOURCE_DIR}/hosts/standalone)
target_link_libraries(hexcaster_engine_stats_tests PRIVATE Threads::Threads)
add_test(NAME engine_stats COMMAND hexcaster_engine_stats_tests)

add_executable(hexcaster_nam_a2_tests test_nam_a2.cpp)
target_link_libraries(hexcaster_nam_a2_tests PRIVATE hexcaster_components)

add_test(NAME nam_a2
  COMMAND hexcaster_nam_a2_tests
    ${neuralaudio_SOURCE_DIR}/Utils/Models/BossWN-a2.nam
    ${neuralaudio_SOURCE_DIR}/Utils/Models/BossWN-standard.nam
)

add_executable(hexcaster_standalone_eq_tests test_standalone_eq.cpp)
target_include_directories(hexcaster_standalone_eq_tests
  PRIVATE ${CMAKE_SOURCE_DIR}/hosts/standalone)
target_link_libraries(hexcaster_standalone_eq_tests
  PRIVATE hexcaster_components hexcaster_params)
add_test(NAME standalone_eq COMMAND hexcaster_standalone_eq_tests)

if(TARGET hexcaster_standalone)
  add_test(NAME standalone_cli
    COMMAND ${CMAKE_COMMAND}
      -DHEXCASTER=$<TARGET_FILE:hexcaster_standalone>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/test_standalone_cli.cmake)
endif()

add_executable(hexcaster_combined_eq_tests test_combined_eq.cpp)
target_include_directories(hexcaster_combined_eq_tests
  PRIVATE ${CMAKE_SOURCE_DIR}/hosts/standalone)
target_link_libraries(hexcaster_combined_eq_tests PRIVATE hexcaster_components hexcaster_params)
add_test(NAME combined_eq COMMAND hexcaster_combined_eq_tests)

if(HEXCASTER_BUILD_STANDALONE AND HEXCASTER_BUILD_TUI)
  add_executable(hexcaster_eq_screen_tests
    test_eq_screen.cpp
    ${CMAKE_SOURCE_DIR}/hosts/standalone/tui/screens/eq_screen.cpp)
  target_include_directories(hexcaster_eq_screen_tests
    PRIVATE ${CMAKE_SOURCE_DIR}/hosts/standalone)
  target_link_libraries(hexcaster_eq_screen_tests PRIVATE hexcaster_params ftxui::dom ftxui::screen)
  add_test(NAME eq_screen COMMAND hexcaster_eq_screen_tests)
endif()
