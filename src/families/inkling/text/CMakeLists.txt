# Inkling 2 tokenizer (CPU): GGUF tokenizer metadata, the inkling2-pre
# pre-tokenizer with its Unicode tables, and the byte-level BPE. Inkling 2 Mini
# and Muse Glimmer bind it.
add_library(gufo_inkling_text STATIC
  inkling_gguf_meta.cpp
  inkling_pretokenizer.cpp
  inkling_tokenizer.cpp
  inkling_unicode.cpp
  inkling_unicode_tables.cpp)
target_include_directories(gufo_inkling_text PUBLIC ${PROJECT_SOURCE_DIR})
target_link_libraries(gufo_inkling_text PUBLIC gufo_core)
