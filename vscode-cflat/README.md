# C♭ for VS Code

Syntax highlighting for `.cb` files, bracket matching, comment toggling, and a `$cbc`
problem matcher, so compile errors from `cbc.py` show up in the Problems panel with
squiggles on the right line and column.

Install it without publishing anything:

```
cd vscode-cflat
npx @vscode/vsce package          # makes cflat-lang-0.1.0.vsix
code --install-extension cflat-lang-0.1.0.vsix
```

Or, for a quick try, copy this folder into `%USERPROFILE%\.vscode\extensions\cflat-lang`
and restart VS Code.

Copy `tasks.json` from this folder into the repo's `.vscode` folder to get a "C♭: run current file"
task on Ctrl+Shift+B, plus "show generated C" and "run all tests". They use the problem matcher.

A language server (hover types, go to definition, live errors) is the next step. The
compiler already knows every type and position, so it can grow a `cbc check --json`
mode for one to use.
