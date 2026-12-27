# Instructions for agents

## Programming

- Use Haiku subagents for programming: with Claude Code, the Agent tool with `model: haiku`.
- Give each one a task with clear limits: the files, what has to work afterwards, and the tests to run. It
  starts without knowing the conversation, so tell it what it needs.
- Agents that work at the same time must not change the same files, or build in the same directory.
- Whoever hands out the work reads the changes and runs the tests before anything is committed.
