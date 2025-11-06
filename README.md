# Custom Shell (myshell)

A simple custom Unix-like shell written in C++17 for the Capstone assignment.

## Features
- Run external commands with arguments
- Pipes (e.g. `ls -l | grep '^d' | wc -l`)
- Redirection: input `<`, output `>` (truncate), append `>>`
- Background execution with `&`
- Builtin commands: `cd`, `exit`, `jobs`, `fg`, `bg`, `help`
- Job control: track jobs, bring background job to foreground
- Signal handling for Ctrl-C and Ctrl-Z

## Build

```bash
make
