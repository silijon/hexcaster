# --- hexcaster_components ---
# Individual DSP stage implementations. Each stage is self-contained
# and implements the ProcessorStage interface.

add_library(hexcaster_components STATIC
  components/src/gain_stage.cpp
  components/src/nam_stage.cpp
  components/src/noise_gate.cpp
  components/src/eq.cpp
  components/src/combined_eq.cpp
)

target_include_directories(hexcaster_components
  PUBLIC
    components/include
)

target_link_libraries(hexcaster_components
  PUBLIC
    hexcaster_params
    NeuralAudio
)

# --- hexcaster_pipeline ---
# Signal flow composition layer. Wires stages and controllers together.
# Depends on components and params; hosts link against this.

add_library(hexcaster_pipeline STATIC
  pipeline/src/pipeline.cpp
  pipeline/src/bloom_controller.cpp
)

target_include_directories(hexcaster_pipeline
  PUBLIC
    pipeline/include
)

target_link_libraries(hexcaster_pipeline
  PUBLIC
    hexcaster_components
    hexcaster_params
)

target_compile_definitions(hexcaster_pipeline PRIVATE
  HEXCASTER_EXPERIMENTAL_BLOOM=$<BOOL:${HEXCASTER_EXPERIMENTAL_BLOOM}>
)
