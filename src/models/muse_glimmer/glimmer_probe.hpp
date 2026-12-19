#pragma once

#include <gufo/ext/gguf_reader.hpp>
#include <string>

namespace gufo::models::muse_glimmer {

/// Strict, GPU-free: true only if `reader` is a `muse-glimmer` GGUF whose
/// hyper-parameters, tensors, shapes and types are all the ones this
/// extension binds. On false, `*reason` (when given) says why.
[[nodiscard]] bool ProbeGlimmerGguf(const core::GgufReader& reader,
                                    std::string* reason);
/// The registry's signature.
[[nodiscard]] bool ProbeGlimmerGguf(const core::GgufReader& reader);

}  // namespace gufo::models::muse_glimmer
