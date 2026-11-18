# Multi-turn conversations

Each turn's prompt is the previous prompt plus the previous response plus a new
user message. The trace is produced by the Python generator and replayed by the
C++ simulator with four policies. The last command disables caching of
generated tokens to show how much of the reuse comes from KV produced during
decode.
