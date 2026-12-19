# Muse Glimmer 1.5 model library.

# Host-only: configuration, weight table and probe. No HIP, so the probe and
# its tests run on machines without a GPU. No provider is registered until the
# runner exists.
gufo_extension_target(
  NAME gufo_muse_glimmer
  SOURCES
    glimmer_config.cpp
    glimmer_weights.cpp
    glimmer_probe.cpp
  LINK_LIBRARIES
    gufo_ext_runtime
    gufo_core
)
if(TARGET gufo_muse_glimmer)
  target_include_directories(gufo_muse_glimmer PUBLIC ${PROJECT_SOURCE_DIR})
endif()

gufo_extension_target(
  NAME muse_glimmer_probe_test
  SOURCES
    tests/glimmer_probe_test.cpp
  LINK_LIBRARIES
    gufo_muse_glimmer
)
gufo_extension_target(
  NAME muse_glimmer_gguf_test
  SOURCES
    tests/glimmer_gguf_test.cpp
  LINK_LIBRARIES
    gufo_muse_glimmer
)

if(TARGET muse_glimmer_probe_test)
  add_test(NAME muse_glimmer.probe COMMAND muse_glimmer_probe_test)
  set_tests_properties(muse_glimmer.probe PROPERTIES
    LABELS "muse_glimmer;cpu")
endif()
if(TARGET muse_glimmer_gguf_test)
  # Reads the model named by GUFO_MUSE_GLIMMER_MODEL; skipped without it.
  add_test(NAME muse_glimmer.gguf COMMAND muse_glimmer_gguf_test)
  set_tests_properties(muse_glimmer.gguf PROPERTIES
    LABELS "muse_glimmer;cpu" SKIP_RETURN_CODE 77)
endif()
