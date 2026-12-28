# Mynah grammar

This is the complete grammar of the Mynah language. If you are new, start with the [guide](guide.md). Installation, how to run, and notes on the implementation are in the [README](../README.md).

## 1. Basic rules

- One statement per line, no semicolons. Blocks use `{ }`.
- A comment runs from `#` to the end of the line.
- Identifiers can be written in any language, not only in English letters.
- Calls always take parentheses: `f(x)`, `print(a, b)`, `ask()`.
- Brackets, blocks, type annotations, and strings inside `${expr}` can be nested up to 256 levels deep; deeper nesting is a compile error.

## 2. Reserved words

| Group | Reserved words |
|---|---|
| Declaring and freeing | `agent` `let` `fn` `free` |
| Flow | `if` `else` `while` `for` `in` `break` `continue` `return` |
| Calls | `ask` `async` `print` |
| Values | `true` `false` `nil` |
| Logic | `and` `or` `not` |
| Types | `int` `number` `string` `bool` `any` `list` `map` |

A reserved word cannot be used as a variable or function name, nor as a map key.

## 3. Values

| Kind | Notation |
|---|---|
| Number | `42`, `3.5`, `-1` |
| String | `"text"` — `${expr}` inserts a value; a literal `${` is `\$` |
| Boolean, nothing | `true`, `false`, `nil` |
| List | `[1, 2, 3]` |
| Map | `{"name": "Minji", 1: "a", key_var: 85, "final " + subject: 70}` |
| Function | A first-class function declared with `fn` (no closures) |

Map keys are ordinary expressions. Literal text keys take quotes, and an unquoted name is read as a variable: in `{subject: 85}` the key is the value of the variable `subject`. The values that can be keys are strings, numbers, and booleans.

## 4. Variables

```mynah
let x = 1
let name: string = "Minji"     # the type annotation is optional
x = 2
x += 1                         # += -= *= /=
free x                         # free it. free a, b works too
```

- `free` breaks the link between a variable and its value. The memory is reclaimed at the next GC if nothing else refers to the value.
- Using a freed variable is an error (a compile error for local variables, a runtime error for global variables). Declaring it again with `let` makes it usable again.
- A local variable can be freed only inside the block where it was declared. Global variables can be freed anywhere.
- Functions cannot be freed.
- Even without `free`, local variables disappear when their block ends.

## 5. Operators

| Group | Operators |
|---|---|
| Arithmetic | `+` `-` `*` `/` `%`, unary `-` |
| String concatenation | `"a" + value` |
| Comparison | `==` `!=` `<` `<=` `>` `>=` |
| Logic | `and` `or` `not` |
| Membership | `value in list`, `key in map`, `character in string` |

- `==` and `!=` compare the contents of lists and maps (key order does not matter for maps).
- `+` and `-` cannot be used on lists and maps. They are changed only through methods.

## 6. Square-bracket access

What goes inside square brackets is an ordinary expression. For a list write the index (starting at 0), for a map write the key.

```mynah
m["name"]                      # the text "name" is the key
xs[0]   xs[-1]                 # numbers as they are
m[key_var]   xs[i]   xs[i + 1] # the value of a variable or an expression
m["name"] = "value"            # writing. += and the like work too
```

- `m[name]` uses the value of the variable `name` as the key. Literal text keys take quotes.
- There is no `m.name` notation. `${ }` is not used in key position (`${ }` is used only inside strings and prompts).
- Reading a slot that does not exist gives `nil` for both lists and maps: `xs[99]`, `m["missing_key"]`. Putting a value into a list slot that does not exist (`xs[99] = 1`) is an error; to append, use `xs.push(value)`.
- You cannot take a character out of a string with square brackets. Use `for character in string` or `list(string)`.

## 7. Flow control

```mynah
if condition { ... } else if condition { ... } else { ... }
while condition { ... }
for i in 0..10 { ... }         # a range
for x in a_list { ... }
for k in a_map { ... }         # goes over the keys
for c in "string" { ... }      # goes over the characters
break
continue
```

## 8. Functions

```mynah
fn add(a: int, b: int) -> int {        # type annotations are optional
  return a + b
}
print(add(1, 2))
```

## 9. Type annotations

| Notation | Meaning |
|---|---|
| `int` `number` `string` `bool` `any` `list` `map` `fn` | Basic types |
| `[T]` | A list of T |
| `{key: T, ...}` | A map that has those keys. Keys are written as bare names: `{name: string}`. Only keys that cannot be written as a name take quotes: `{"final score": int}` |
| `["a", "b"]` | One of these strings (write at least two) |
| `T?` | T or `nil` |

- Types are written in `let name: type`, on function parameters and `-> return type`, and in `ask(...) -> type`.
- Only the places you annotate are checked at run time.
- There is no `"a"|"b"` notation.

## 10. Type conversion

Calling a type name like a function converts a value to that type.

| Call | Result |
|---|---|
| `string(value)` | The value as text. `string(29)` → `"29"` |
| `string(list, separator)` | The elements joined with the separator. `string(["a", "b"], ", ")` → `"a, b"` |
| `number(value)` | As a number. A string that cannot be read gives `nil`; `true`/`false` give `1`/`0` |
| `int(value)` | As an integer, dropping the fractional part. `int("-2.9")` → `-2` |
| `bool(value)` | Only `nil` and `false` are `false`; everything else is `true` (`0` and `""` are `true` too) |
| `list(value)` | A list is copied, a string becomes its characters, a map becomes its keys |
| `map(value)` | A map is copied, a `[[key, value], ...]` list becomes a map |

- Values of a kind that cannot be converted (`number([1])`, `list(3)`, and so on) are a runtime error.
- Copies are shallow.
- `any` has no conversion function. Writing a type name alone, without parentheses, is a compile error.

## 11. List and map methods

They are called only in the form `target.name(args)`. All of them except `pick` change the target in place.

| Call | What it does | Returns |
|---|---|---|
| `xs.push(value)` | Append to the end | `xs` |
| `xs.push(list)` | Append the elements to the end | `xs` |
| `m.push(map)` | Merge the map. For equal keys, the value from the later map wins | `m` |
| `xs.remove(value)` | Remove every element equal to that value | `xs` |
| `xs.remove([value, ...])` | Remove all of the values in the list | `xs` |
| `m.remove(key)` | Delete the key:value pair by key | `m` |
| `m.remove([key, ...])` | Delete the keys in the list | `m` |
| `xs.sort()` | Sort by value | `xs` |
| `m.sort()` | Sort by key | `m` |
| `m.sort_by_value()` | Sort by value (same as `sort()` on a list) | `m` |
| `xs.shift()` | Remove from the front (lists only) | The removed value (`nil` if empty) |
| `xs.pop()` | Remove from the end (lists only) | The removed value (`nil` if empty) |
| `xs.shuffle()` | Put the elements in a random order (lists only) | `xs` |
| `xs.pick()` | A random element. The list does not change (lists only) | The element (`nil` if empty) |

- The same name does the same job on lists and maps: `push` adds, `remove` removes, `sort` sorts.
- The only way to put a single key:value pair into a map is `m["key"] = value`. There is no `m.set` or `m.add`.
- Everything except `shift`, `pop`, and `pick` returns the target, so calls can be chained: `m.push({"a": 1}).remove("b")`.
- When `push` or `remove` is given a list, it always handles the elements inside one by one. To treat the list itself as a single element, wrap it once more: `xs.push([[1, 2]])`, `xs.remove([[1, 2]])`.
- `remove` simply skips missing values, missing keys, and values that cannot be keys (`nil` and so on). In a method argument a key is a value, so write it as a string: `m.remove("name")`.
- The sort order is booleans < numbers < strings < everything else, and equal values keep their original order. `nil`, lists, maps, and functions gather at the end in their original order.
- Only these methods can follow a dot. Method names are not reserved words, so they can be used as variable names.
- Get the list of a map's keys with `list(m)`.

Cases that are a runtime error:

| Call | Runtime error |
|---|---|
| `push` | The target is neither a list nor a map; a map was given a value that is not a map |
| `remove` `sort` `sort_by_value` | The target is neither a list nor a map |
| `shift` `pop` `shuffle` `pick` | The target is not a list |

An unknown method name, a wrong number of arguments, and `xs.shift` without parentheses are compile errors.

## 12. Built-in functions

| Function | What it does |
|---|---|
| `print(value, ...)` | Print the values on one line |
| `len(value)` | The number of characters in a string, the number of elements in a list or map |
| `type(value)` | The type name as a string |
| `split(string, separator)` | A list of the pieces of the string |
| `args()` | The arguments written after the script name at launch (a list of strings) |
| `input()`, `input(prompt text)` | Read one line while running, as a string without the line break. An empty line is `""`; at end of input, `nil` |
| `log(value, ...)` | Write one line to the log file only, without printing it to the screen |
| `sleep(seconds)` | Pause for that long. Fractions are allowed |
| `await(value, ...)` | Wait for every pending `async ask` among the values, including those inside lists and maps. Returns `nil` |
| `to_json(value)`, `from_json(string)` | Convert to JSON, read JSON |
| `gc()` | Run the GC right away |
| `time()` | The current time in seconds since 1970-01-01 UTC, with fractions. Keeps counting during `sleep` and `ask`, so use it to measure how long something took |
| `date()`, `date(format)`, `date(format, time)` | A local date and time as a string, now or at that time (seconds, as from `time()`): `"2026-12-21 14:05:09"`. The format uses strftime conversions: `date("%Y/%m/%d")` → `"2026/12/21"` (`%Z` is not allowed) |
| `datetime()`, `datetime(time)` | A local date and time split into a map: `{"year": 2026, "month": 12, "day": 22, "hour": 14, "minute": 5, "second": 9, "weekday": 2, "yearday": 356}`. `weekday` is 1 (Monday) to 7 (Sunday); `yearday` is 1 on January 1st |
| `timestamp(map)` | The reverse of `datetime`: a map to seconds. `year` is required; `month` and `day` default to 1, the rest to 0. Values past their range carry over: `"month": 13` is January of the next year. `weekday` and `yearday` are ignored; any other key is an error |
| `parse_date(string)` | Read `"2026-12-22"`, `"2026-12-22 14:05"`, or `"2026-12-22 14:05:09"` (`T` in place of the space works too) as local time and return the seconds. `nil` if the text is in another form or names a day that does not exist |
| `rand()`, `rand(a, b)` | A random number from 0 up to (not including) 1; a random integer from `a` to `b`, both included. Not for passwords or keys |
| `seed(n)` | Fix the random sequence with an integer, so that a run can be repeated. The same seed gives the same numbers on every OS. Without it, each run differs |
| `clock()` `sqrt(x)` `floor(x)` | CPU time used by the program (seconds), square root, round down |

Times are numbers: seconds since 1970-01-01 UTC. Add seconds to move a time (`time() + 86400` is a day later); to keep the same clock time across a daylight-saving change, go through a map: `let d = datetime()`, `d["day"] += 1`, `timestamp(d)`. Times from 1970 to 3000 work; others are a runtime error (`parse_date` returns `nil`).

### Log file

Everything that passes across the screen during a run is also written to the log file as is. The date and time appear only on the start and end lines.

```
# report_card.myn

(2026-01-02 03:04:05 start)

== Term 1 report card ==
Name: Minji
start Minji
[ask] helper: Look at the following report card and give one line of encouragement. …
[answer] helper: Everyone did well!
Runtime error: ...
  [line 12] <script>

(2026-01-02 03:04:12 end)
```

| What is recorded | How it appears in the log |
|---|---|
| `print()` output | Same as on screen |
| `input()` | As on screen, the entered text right after the prompt: `Name: Minji` |
| Compile errors, runtime errors | Same as on screen (including the call trace) |
| `log(value, ...)` | The values on one line. Not shown on screen, recorded in the log only |
| Prompt sent to an agent | `[ask] agent-name: prompt` — only the first 100 characters, followed by `…` if longer (newlines become spaces) |
| Result returned by an agent | `[answer] agent-name: result` (in full) |
| `async ask` | The same two lines with a serial number: `[ask #3] agent-name: prompt` when it starts, `[answer #3] agent-name: result` when it is waited for |

- Each run starts with `# script-file-name` and `(yyyy-mm-dd hh:mm:ss start)` and ends with `(yyyy-mm-dd hh:mm:ss end)`, with blank lines in between. The end line is written even when the run ends with an error.
- You set the log file with `--log path` at launch. If you do not, it is the script name with `.myn` replaced by `.log` (`a.myn` → `a.log`).
- The file is not cleared on each run; new output is appended to the end.
- A new log file is readable by its owner only, since it holds prompts and answers. The default log is not opened through a symbolic link (a link planted next to the script could otherwise redirect the output into another file); a path given with `--log` is followed even if it is a link, so `--log /dev/stderr` works.
- If the log file cannot be opened, Mynah reports it once and keeps running without logging (calling `log()` directly is then a runtime error).

```sh
./mynah --log run.log script.myn arg1 arg2
./mynah -- -odd-name.myn arg1         # '--' ends the options: the next argument is the script even if it starts with '-'
```

## 13. Agents

Declare the agents you use with `agent` at the top of the file, and call them with `ask`.

```mynah
agent claude                                      # the first one declared is the default agent
agent reviewer = claude {model: "sonnet", tools: ["Read"], dir: "."}
agent coder = codex
agent gem = gemini
agent agy = antigravity
agent mine = cli {cmd: "my-agent", args: ["--quiet"]}

let sum = ask(claude) -> int /*
  What is the sum of the multiples of 3 from 1 to 100?
*/
let answer = ask() /* Ask the default agent and receive a string */
```

| Kind | Command it runs | How the result is received |
|---|---|---|
| `claude` | [Claude Code](https://claude.com/claude-code): `claude -p --output-format json ... -- prompt` | JSON output; the type is passed with `--json-schema` |
| `codex` | Codex CLI: `codex exec --skip-git-repo-check -- prompt` | Standard output |
| `gemini` | Gemini CLI: `gemini -p prompt` | Standard output |
| `antigravity` | [Antigravity CLI](https://antigravity.google/product/antigravity-cli): `agy -p prompt` | Standard output |
| `cli` | Any other program: `cmd [args...] prompt` | Standard output |

- Agents are declared before any other statement. Every kind works by running a command-line program, without going through a shell, so a prompt is safe no matter what characters it contains.
- On Windows, a program installed with npm (a `.cmd` file) is started directly, without the command prompt. Any other batch file is run by the command prompt, with the prompt quoted so that no character in it acts as a command; a prompt with line breaks cannot be passed to such a file.
- Options are written as literals (a string, `true`/`false`, or a list of strings). Common: `cmd` (the executable; required for `cli`), `args` (extra command-line arguments), `model`, `system` (system prompt), `dir` (working directory). `claude` only: `tools` (allowed tools), `permission`. `cli` has no `model` option.
- For the kinds that answer on standard output, `-> type` appends a JSON Schema instruction to the end of the prompt, and the JSON is extracted from the returned text. `system` is prepended to the prompt.
- If you leave the name in `ask(name)` empty, the default agent is used. The parentheses cannot be omitted.
- If you omit `-> type`, the answer comes back as a string. The returned value is checked against the type.
- What is inside `/* */` is not a comment but the prompt. It can span multiple lines; leading and trailing blank lines and the common indentation are stripped.
- `${expr}` inside a prompt inserts the value at that spot (lists and maps as JSON). Write a literal `${` as `\$`, and a `*/` that does not close the block as `\*/`.
- `ask` is an expression, so it can be used anywhere: in `let`, `if`, `return`, or a function argument. Using `agent` where an expression is expected is a compile error.

### Async

```mynah
let a = async ask(reviewer) -> [string] /* Review file A */
let b = async ask(coder) -> int /* Count the tests */
await(a, b)
```

| Rule | Details |
|---|---|
| `async ask(...)` | Starts the agent and returns a pending value right away. `async` can only be followed by an `ask` call |
| `await(value, ...)` | Waits for every pending value among the arguments, including those inside lists and maps |
| Using a pending value | Arithmetic, comparison, `print`, `if`, indexing, and built-in functions and methods wait for it and continue with the result |
| Moving a pending value | Assignment, list and map literals, arguments of your own functions, `return`, `push`, `pop`, `shift` do not wait. `len(xs)` waits only if `xs` itself is pending |
| Errors | A failed agent or an answer that does not match `-> type` raises the runtime error where the value is waited for |
| Type annotations | A pending value passes a variable or parameter annotation; the answer is checked against the ask's own `-> type` when it arrives |
| Limit | At most 8 agents run at once; a further `async ask` waits for one to finish |
| Unused asks | An ask that nothing refers to any more is stopped when the GC frees it, and asks still running at the end of the script are stopped |
