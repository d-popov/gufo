# Muse Glimmer 1.5 model library.

# Host-only: configuration, weight table, probe, text front-end and the CPU
# references of the HIP operators. No HIP, so the probe and its tests run on
# machines without a GPU. No provider is registered until the runner exists.
gufo_extension_target(
  NAME gufo_muse_glimmer
  SOURCES
    glimmer_config.cpp
    glimmer_weights.cpp
    glimmer_probe.cpp
    glimmer_reference.cpp
    text/glimmer_chat_template.cpp
    text/glimmer_python_json.cpp
    text/glimmer_request.cpp
    text/glimmer_stream_dialect.cpp
  LINK_LIBRARIES
    gufo_ext_runtime
    gufo_core
)
if(TARGET gufo_muse_glimmer)
  target_include_directories(gufo_muse_glimmer PUBLIC ${PROJECT_SOURCE_DIR})
endif()

# HIP: the single-session forward pass (no provider yet), its operators, the
# synthetic kernel test and the llama.cpp comparison oracle.
gufo_extension_target(
  NAME gufo_muse_glimmer_hip
  SOURCES
    glimmer_engine.cpp
  LINK_LIBRARIES
    gufo_muse_glimmer
    gufo_core
    gufo_ext_hip
    gufo_qwen_kernels
    hip::host
)
if(TARGET gufo_muse_glimmer_hip)
  gufo_extension_hip_sources(gufo_muse_glimmer_hip
    SOURCES
      hip/glimmer_kernels.hip
  )
  target_include_directories(gufo_muse_glimmer_hip PUBLIC ${PROJECT_SOURCE_DIR})
endif()

gufo_extension_target(
  NAME muse_glimmer_kernels_test
  SOURCES
    tests/hip/glimmer_kernels_test.cpp
  LINK_LIBRARIES
    gufo_muse_glimmer_hip
    hip::host
)
if(TARGET muse_glimmer_kernels_test)
  add_test(NAME muse_glimmer.kernels COMMAND muse_glimmer_kernels_test)
  set_tests_properties(muse_glimmer.kernels PROPERTIES
    LABELS "gpu;hip;rdna35;muse-glimmer")
endif()

# Run by hand against the real weights (docs/internal/models/muse-glimmer-1.5/
# QUALITY.md and BENCHMARKS.md); not CTest tests.
gufo_extension_target(
  NAME muse_glimmer_oracle
  SOURCES
    tests/oracle/glimmer_oracle.cpp
  LINK_LIBRARIES
    gufo_muse_glimmer_hip
)
gufo_extension_target(
  NAME muse_glimmer_bench
  SOURCES
    tests/bench/glimmer_bench.cpp
  LINK_LIBRARIES
    gufo_muse_glimmer_hip
    gufo_inkling_text
)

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

gufo_extension_target(
  NAME muse_glimmer_tokenizer_test
  SOURCES
    tests/glimmer_tokenizer_test.cpp
  LINK_LIBRARIES
    gufo_ext_runtime
    gufo_inkling_text
)
if(TARGET muse_glimmer_tokenizer_test)
  target_compile_definitions(muse_glimmer_tokenizer_test PRIVATE
    GLIMMER_TOKENIZER_GOLDENS="${GUFO_EXTENSION_BUILD_ROOT}/tests/goldens/glimmer_tokenizer.tsv")
endif()

if(TARGET muse_glimmer_probe_test)
  add_test(NAME muse_glimmer.probe COMMAND muse_glimmer_probe_test)
  set_tests_properties(muse_glimmer.probe PROPERTIES
    LABELS "muse-glimmer;cpu")
endif()
if(TARGET muse_glimmer_gguf_test)
  # Reads the model named by GUFO_MUSE_GLIMMER_MODEL; skipped without it.
  add_test(NAME muse_glimmer.gguf COMMAND muse_glimmer_gguf_test)
  set_tests_properties(muse_glimmer.gguf PROPERTIES
    LABELS "muse-glimmer;cpu" SKIP_RETURN_CODE 77)
endif()
if(TARGET muse_glimmer_tokenizer_test)
  # llama.cpp token-id goldens over the vocabulary of the model named by
  # GUFO_MUSE_GLIMMER_MODEL; skipped without it.
  add_test(NAME muse_glimmer.tokenizer COMMAND muse_glimmer_tokenizer_test)
  set_tests_properties(muse_glimmer.tokenizer PROPERTIES
    LABELS "muse-glimmer;cpu" SKIP_RETURN_CODE 77)
endif()

gufo_extension_target(
  NAME muse_glimmer_template_test
  SOURCES tests/text/glimmer_template_test.cpp
  LINK_LIBRARIES gufo_muse_glimmer
)
gufo_extension_target(
  NAME muse_glimmer_dialect_test
  SOURCES tests/text/glimmer_dialect_test.cpp
  LINK_LIBRARIES gufo_muse_glimmer
)
if(TARGET muse_glimmer_template_test)
  target_compile_definitions(muse_glimmer_template_test PRIVATE
    MUSE_GLIMMER_TEXT_GOLDENS_DIR="${GUFO_EXTENSION_BUILD_ROOT}/tests/text/goldens")
  add_test(NAME muse_glimmer.template COMMAND muse_glimmer_template_test)
  set_tests_properties(muse_glimmer.template PROPERTIES LABELS "muse-glimmer;cpu")
endif()
if(TARGET muse_glimmer_dialect_test)
  add_test(NAME muse_glimmer.dialect COMMAND muse_glimmer_dialect_test)
  set_tests_properties(muse_glimmer.dialect PROPERTIES LABELS "muse-glimmer;cpu")
endif()

if(BUILD_TESTING)
  # The parity comparator refuses dumps it cannot compare; skipped without numpy.
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME muse_glimmer.compare_dumps
    COMMAND ${Python3_EXECUTABLE}
      ${GUFO_EXTENSION_BUILD_ROOT}/tests/oracle/glimmer_compare_dumps_test.py)
  set_tests_properties(muse_glimmer.compare_dumps PROPERTIES
    LABELS "muse-glimmer;cpu" SKIP_RETURN_CODE 77)
endif()
