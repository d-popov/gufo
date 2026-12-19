# Inkling family libraries: code more than one model with the inkling2-pre
# tokenizer (tokenizer.ggml.pre "inkling2") shares. Like the Qwen family, each
# library directory owns a `library.json` whose `depends` the repository gate
# compares with the real include graph; family code never includes a model.
#
#   text   byte-level BPE tokenizer, inkling2-pre pre-tokenizer, Unicode
#          tables and GGUF tokenizer metadata (CPU)
#
# Headers are forwarded under include/gufo/ext/families/inkling/.
add_subdirectory(text)
