---
description: Split a task across coder-1, coder-2, and coder-3 in parallel
agent: lead
---

Break down the following task into up to 3 independent, non-overlapping file assignments and dispatch `@coder-1`, `@coder-2`, and `@coder-3` in parallel:

Task: $ARGUMENTS

Strict execution rules:
1. **Prep Shared Headers First**: Before dispatching subagents, inspect existing headers and update any shared structs/signatures so all coders compile against the exact same interfaces.
2. **Assign Distinct Files**: Give each coder (`@coder-1`, `@coder-2`, `@coder-3`) explicit, non-overlapping files to create or edit, and tell them which headers/peer files to read for context.
3. **Launch Simultaneously**: Invoke `@coder-1`, `@coder-2`, and `@coder-3` in parallel in a single turn.
4. **Integrate & Build**: After all coders finish, update shared build files (`Makefile` / linker scripts) if needed and run the build to verify everything compiles cleanly.
