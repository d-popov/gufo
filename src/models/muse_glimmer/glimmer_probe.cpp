#include "src/models/muse_glimmer/glimmer_probe.hpp"

#include "src/models/muse_glimmer/glimmer_weights.hpp"

namespace gufo::models::muse_glimmer {

bool ProbeGlimmerGguf(const core::GgufReader& reader, std::string* reason) {
  // Binding is the probe: it checks `general.architecture` first, then only
  // indexes the mapping, so it stays cheap and GPU-free.
  return Weights::Bind(reader, reason).has_value();
}

bool ProbeGlimmerGguf(const core::GgufReader& reader) {
  return ProbeGlimmerGguf(reader, nullptr);
}

}  // namespace gufo::models::muse_glimmer
