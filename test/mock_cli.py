#!/usr/bin/env python3
# A mock program for tests that imitates a CLI agent answering on standard output (codex exec, gemini -p, agy -p, etc.)
# The last argument is the prompt. When a type is given, "JSON Schema: {...}" is appended to the prompt.
import json, os, sys

sys.stdout.reconfigure(encoding="utf-8")   # Windows would otherwise answer in the system code page

MARK = "JSON Schema: "
argv = sys.argv[1:]
full = argv[-1]
segs = full.split("\n\n")
prompt = segs[1] if segs[0].startswith("[System]") and len(segs) > 1 else segs[0]   # the system option arrives at the front

# "SLEEP <seconds> <rest>": answer <rest> after a delay (for testing async ask)
if prompt and prompt.startswith("SLEEP "):
    import time
    _, secs, prompt = prompt.split(" ", 2)
    time.sleep(float(secs))
    full = full.replace("SLEEP " + secs + " ", "", 1)

def gen(s):
    if "enum" in s: return s["enum"][0]
    if "anyOf" in s: return gen(s["anyOf"][0])
    t = s.get("type")
    if t == "string": return "example"
    if t == "number": return 3.5
    if t == "integer": return 7
    if t == "boolean": return True
    if t == "array": return [gen(s["items"]), gen(s["items"])]
    if t == "object": return {k: gen(v) for k, v in s["properties"].items()}
    return None

if prompt == "ERROR":
    print("mock error: login required", file=sys.stderr); sys.exit(1)
elif prompt == "EMPTY":
    pass
elif prompt == "ARGS":
    print(json.dumps(argv, ensure_ascii=False))
elif prompt == "PWD":
    print(os.getcwd())
elif prompt == "WRONGTYPE":
    print('{"value": "wrong value"}')
elif prompt == "BADFORMAT":
    print("an answer that is not JSON")
elif MARK in full:                              # imitates a model that follows the format instruction (and adds chatter around it)
    schema = json.loads(full[full.index(MARK) + len(MARK):])
    print("Here is the result:\n```json\n" + json.dumps(gen(schema), ensure_ascii=False) + "\n```")
else:
    print("mock answer: " + full)
