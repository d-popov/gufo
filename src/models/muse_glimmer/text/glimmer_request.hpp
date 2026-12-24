#pragma once

#include <gufo/ext/text.hpp>
#include <string>
#include <string_view>

#include "src/models/muse_glimmer/text/glimmer_chat_template.hpp"

namespace gufo::models::muse_glimmer::text {

/// Maps the existing request fields to the template. The runner supplies the
/// date (strftime_now's YYYY-MM-DD); an empty date omits it. Always appends the
/// generation prompt. Unsupported reasoning controls return an error rather
/// than silently changing the requested mode: the template has no off mode,
/// minimal/max effort or numeric reasoning budget.
[[nodiscard]] bool RenderRequest(const ext::ChatRequest& request,
                                 std::string_view current_date, Rendered* out,
                                 std::string* error);

}  // namespace gufo::models::muse_glimmer::text
