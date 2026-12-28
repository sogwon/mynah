---
name: mynah
description: Write, run, and debug programs in Mynah (.myn files), a small scripting language where AI-agent calls (`ask`) are part of the syntax, and set up a computer for it (install the interpreter, VS Code syntax highlighting, opening .myn files with an editor). Use when the user asks for a Mynah script, mentions a .myn file or the `mynah` command, wants a script that calls Claude Code, Codex CLI, Gemini CLI, or Antigravity CLI and uses the answers as typed values, or asks to set up their editor or file type for Mynah.
---

# Mynah

Mynah is a small interpreted language. A script declares agents at the top and calls them with `ask`; the answer comes back as a typed value (number, string, list, map), not as prose.

Mynah is not Python or JavaScript. Do not guess its syntax: before writing more than a few lines, read the grammar reference.

- In a checkout of the Mynah repository: `docs/grammar.md` (rules) and `docs/guide.md` (tutorial)
- Otherwise fetch: `https://raw.githubusercontent.com/sogwon/mynah/main/docs/grammar.md`

## Setup

Check that the interpreter exists with `mynah --version`. If it does not:

```sh
git clone https://github.com/sogwon/mynah && cd mynah
cc -O2 -o mynah mynah.c -lm        # needs only a C compiler
```

On Windows build with `gcc -O2 -o mynah.exe mynah.c` (MinGW) or `cl /O2 /std:c11 /utf-8 mynah.c` (MSVC).

Then run it as `./mynah` from that folder, or tell the user how to put it on their PATH. Do not install it system-wide without asking.

## Editor and file type

Do these only when the user asks for editor setup, and say what you are about to change before changing it. Both change settings outside the project.

**VS Code syntax highlighting.** The extension is in the `vscode` folder next to this file (it is not published on the Marketplace). The install script copies it into the user's VS Code extensions folder, replacing an earlier copy. Afterwards ask the user to restart VS Code.

| System | Command |
|---|---|
| macOS, Linux | `sh scripts/install-vscode.sh` |
| Windows | `powershell -ExecutionPolicy Bypass -File scripts\install-vscode.ps1` |

It gives `.myn` files the language "Mynah": highlighting, `#` comment toggling, bracket closing, two-space indentation. For an editor that keeps its extensions elsewhere (VSCodium, Cursor), pass that folder as the argument.

**Opening .myn files by double-click.** The scripts next to this file make an app the default for `.myn`, for the current user. Each takes the app as an optional argument (default: Visual Studio Code) and prints what opens `.myn` afterwards. Pick the one for the user's system:

| System | Command | What it changes |
|---|---|---|
| macOS | `swift scripts/open-myn-with.swift ["/Applications/App.app"]` | The default app, as Finder's Get Info > Open with > Change All does |
| Linux | `sh scripts/open-myn-with.sh [app.desktop]` | Adds the type `text/x-mynah` for `*.myn` under `~/.local/share/mime`, then sets its default app with `xdg-mime` |
| Windows | `powershell -ExecutionPolicy Bypass -File scripts\open-myn-with.ps1 ["C:\path\app.exe"]` | Registry keys under `HKCU\Software\Classes` (`.myn` and `Mynah.Script`) |

On Windows, an app the user already chose through "Open with > Always" wins over this setting; the script says so when that is the case.

GitHub does not know Mynah, so `.myn` files are not highlighted there.

## Running

```sh
mynah script.myn arg1 arg2        # arguments after the script name reach args()
mynah --log run.log script.myn    # choose the log file (default: script.log next to the script)
```

Every run appends what appeared on screen, plus each agent prompt and answer, to the log file. Read the log to debug agent calls.

To run a script from a Node.js or Python program, such as a web server, use `npm install mynah-node` or `pip install mynah-python` instead of starting `mynah` yourself. The script reads its input with `from_json(input())` and prints its result as JSON on the last line; `run(...).json()` returns it. The package still needs the `mynah` program (on the `PATH` or in `MYNAH_BIN`). Details: section 12 of https://sogwon.github.io/mynah/guide.html.

## A complete example

```mynah
agent claude                                  # declared first, so it is the default agent
agent reviewer = claude {model: "sonnet", tools: ["Read", "Grep"], dir: "."}

fn sentiment(review: string) -> ["positive", "negative", "neutral"] {
  return ask() -> ["positive", "negative", "neutral"] /*
    What is the sentiment of this review?

    ${review}
  */
}

let reviews = ["Fast shipping, great quality", "Broke after two days"]
let counts = {"positive": 0, "negative": 0, "neutral": 0}
for r in reviews {
  counts[sentiment(r)] += 1
}
print(counts)

let issues = ask(reviewer) -> [{file: string, problem: string}] /*
  List up to three problems in the source files of this folder.
*/
for item in issues { print(item["file"], item["problem"]) }
```

## Mistakes to avoid

- `/* ... */` is **not a comment**. It is the prompt sent to the agent, and it is only valid right after `ask(...)` or `ask(...) -> type`. Comments use `#`.
- `agent` declarations come before every other statement in the file.
- Calls always take parentheses: `print(x)`, `ask()`. There are no semicolons; one statement per line.
- Maps: literal keys take quotes, `{"name": "Minji"}` and `m["name"]`. An unquoted name is a variable. There is no `m.name`.
- In a *type*, map keys are bare names: `-> {name: string, age: int}`.
- Lists and maps change only through methods: `xs.push(v)`, `xs.pop()`, `xs.shift()`, `xs.remove(v)`, `xs.sort()`, `m.push(other_map)`, `m.remove(key)`. `+` does not join lists.
- Conversions are type names called like functions: `string(29)`, `int("42")`, `number("3.5")`, `string(list, ", ")` to join. Input from `input()` is a string, or `nil` at end of input.
- Strings use double quotes only; `${expr}` interpolates in strings and prompts. Write a literal `${` as `\$`.
- No closures, no classes, no imports, no `elif` (write `else if`), no string indexing (use `for ch in s` or `list(s)`).
- Reserved words (including the type names `int number string bool any list map`) cannot be variable names or map keys.
- Types are optional and checked at run time only where written. `T?` means T or `nil`; `["a", "b"]` as a type means one of those strings.

## Several agents at once

```mynah
let a = async ask() -> [string] /* Three advantages of remote work */
let b = async ask() -> [string] /* Three disadvantages of remote work */
await(a, b)                       # both run at the same time; wait here for both
print(len(a), len(b))
```

Use `async` for agents that read or think. Agents that edit files in the same folder at the same time can overwrite each other; give each its own `dir`.

## Working method

1. Write the script, then run it. A compile error names the line; fix and rerun.
2. An `ask` runs a real agent and can take a while and use the user's quota. While developing the surrounding logic, test with the mock agent if the repository is available: `agent mock = claude {cmd: "test/mock_claude.py"}`. Say so when a result came from a mock.
3. When an answer does not match `-> type`, the run stops with an error. Make the prompt more specific instead of loosening the type.
4. Agents run as command-line programs under the user's own login (Claude Code, Codex CLI, Gemini CLI, Antigravity CLI). Mynah does not use API keys; never add one.
