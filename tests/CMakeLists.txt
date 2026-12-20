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

if(HEXCASTER_BUILD_STANDALONE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(ALSA REQUIRED)
  add_executable(hexcaster_aux_audio_tests
    test_aux_audio.cpp
    ${CMAKE_SOURCE_DIR}/hosts/standalone/aux_audio/aux_audio_mixer.cpp
    ${CMAKE_SOURCE_DIR}/hosts/standalone/aux_audio/aux_audio_source.cpp
  )
  target_include_directories(hexcaster_aux_audio_tests
    PRIVATE ${CMAKE_SOURCE_DIR}/hosts/standalone)
  target_link_libraries(hexcaster_aux_audio_tests
    PRIVATE ALSA::ALSA Threads::Threads)
  add_test(NAME aux_audio COMMAND hexcaster_aux_audio_tests)
endif()

add_executable(hexcaster_nam_a2_tests test_nam_a2.cpp)
target_link_libraries(hexcaster_nam_a2_tests PRIVATE hexcaster_components)

add_test(NAME nam_a2
  COMMAND hexcaster_nam_a2_tests
    ${neuralaudio_SOURCE_DIR}/Utils/Models/BossWN-a2.nam
    ${neuralaudio_SOURCE_DIR}/Utils/Models/BossWN-standard.nam
)
