# Per-context demand-mapped state of a text runner session

Text runner session classes (`src/ext/text.hpp`):
- `TextModelRunner::SessionDemandMappedBytes(max_context)` reports the
  demand-mapped part of `SessionStateBytes(max_context)`. The default returns
  `ResourceClaim().demand_mapped_state_bytes`, which is made for
  `Descriptor().max_context`.
- When named session classes do not all fit at full context, the host shares
  their demand-mapped state, as it does for unnamed sessions, instead of
  refusing the configuration. Runners with several session classes should
  override it so each class reports its own context.

Existing runners keep compiling and behave as before. They must be rebuilt
against the new header.
