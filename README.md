# Crash Shell

A small UNIX shell written in C for Linux, WSL, or macOS terminals.

## Features

- External command execution
- Built-ins: `cd`, `exit`, `jobs`, `fg`, `bg`
- Background jobs with `&`
- Pipelines with `|`
- Command separators with `;`
- Redirections: `<`, `>`, `>>`
- Foreground/background job control with process groups

## Build

```bash
make
```

## Run

```bash
./crash
```

## Example commands

```bash
ls -l
pwd
cd /
echo hello
sleep 5 &
jobs
cat /etc/passwd | grep root | wc -l
echo hello > out.txt
cat < out.txt
sleep 20
# press Ctrl-Z
jobs
bg %1
fg %1
```

## Notes

This shell intentionally keeps parsing simple:

- supports double-quoted strings like `echo "hello world"`
- does not support single-quote parsing, variable expansion, globbing, `&&`, `||`, `2>`, or subshells

## Files

- `crash_shell.c` — full implementation
- `Makefile` — build commands
- `README.md` — usage notes
- `.gitignore` — ignores build outputs
