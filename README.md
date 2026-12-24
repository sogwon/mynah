# Mynah Language

**Mynah is an interpreted language with AI-agent calls built into the language itself.**
You declare the agents you want to use with `agent` at the top of the file, then call them from ordinary code with `ask` and a prompt block (`/* */`). The result comes straight back as a value of the type you specified (number, string, list, or map), ready to use.

It is a bytecode interpreter in a single C file (`mynah.c`, about 4,900 lines) and builds with nothing but a C compiler, with no external libraries. Ordinary code runs 1.5 to 2 times faster than Python.

```mynah
agent claude                              # the first agent declared is the default
agent coder = codex

let sum = ask(claude) -> int /*
  What is the sum of the multiples of 3 from 1 to 100?
*/
print(sum + 1)                             # a real integer, so you can compute with it right away

let review = "Shipping was slow, but the quality is the best"
if ask(coder) -> ["positive", "negative", "neutral"] /* What is the sentiment of this review? ${review} */ == "positive" { print("Good review") }
```

## Build and run

Ready-built programs for Linux, macOS, and Windows are on the [releases page](https://github.com/sogwon/mynah/releases). To build it yourself:

```sh
cc -O2 -o mynah mynah.c -lm            # Windows: gcc -O2 -o mynah.exe mynah.c
./mynah examples/demo.myn
./mynah examples/sample.myn term1   # a sample that exercises most of the syntax (runs with a mock agent)
./mynah -d examples/demo.myn          # show the compiled bytecode
./mynah --gc-stress examples/demo.myn # run the GC every time an object is created (for verification)
./mynah --version                     # show the version
./mynah --manual-gc examples/demo.myn # do not run the GC automatically, only when gc() is called
./mynah script.myn a b 3              # everything after the script name is an argument to the script: args()
./mynah --log run.log script.myn      # set the log file (default: script.log)
./mynah -- -script.myn                # '--' ends the options, for a script whose name starts with '-'
```

## Documentation

- [Guide](docs/guide.md): learn the language step by step
- [Grammar reference](docs/grammar.md): every rule, built-in function, and agent option
- [Website](https://sogwon.github.io/mynah/): the same documents in 30 languages
- [`examples/`](examples): sample programs. `sample.myn`, `agent_test.myn`, and `async_test.myn` run with the mock agents in `test/`, with nothing to install
- [`node/`](node), [`python/`](python): run Mynah scripts from Node.js or Python, for example from a web server: `npm install mynah-node`, `pip install mynah-python`
- [`skills/mynah`](skills/mynah): a Claude Code skill that teaches Claude to write and run Mynah and to set up VS Code and the `.myn` file type. Install it with `cp -r skills/mynah ~/.claude/skills/`

## Implementation

- Source → lexer → Pratt parser compiling to bytecode in a single pass → stack VM
- Computed-goto dispatch; variables are resolved to slot numbers at compile time
- Instructions that fuse common patterns (`n - 1` → `SUB_K`, `if n < 2` → `JLT_K`, and so on)
- A mark-and-sweep GC that manages strings, lists, and maps. It runs automatically when allocation passes a threshold, and can also be run directly with `gc()`

| Benchmark | Mynah | Python 3.13 |
|---|---|---|
| fib(32) | 0.10 s | 0.20 s |
| for loop, 30 million iterations | 0.78 s | 1.69 s |
| while loop, 20 million iterations | 0.58 s | 0.82 s |
| List, 3 million | 0.15 s | 0.37 s |
| Map, 500,000 | 0.08 s | 0.13 s |

## Status

This is release version 1.4.

## License

[MIT](LICENSE) © 2026 Sogwon Choé
