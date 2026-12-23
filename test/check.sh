#!/bin/sh
# Runs the checks. From the repository root:  sh test/check.sh [path to the mynah program]
# Needs node, and python3 for the mock agents.
mynah=${1:-./mynah}
tmp=${TMPDIR:-/tmp}/mynah-check-$$
mkdir -p "$tmp"
trap 'rm -rf "$tmp"' EXIT
bad=0

run() {     # run <name> <text the output must contain> <script> [args...]
  name=$1; want=$2; shift 2
  if "$mynah" --log "$tmp/log" "$@" > "$tmp/out" 2>&1 && grep -q "$want" "$tmp/out" && ! grep -q FAILED "$tmp/out"; then
    echo "ok      $name"
  else
    echo "FAILED  $name"; sed 's/^/        /' "$tmp/out"; bad=1
  fi
}

"$mynah" --version || bad=1
run "language"      "elapsed"        examples/demo.myn
run "features"      ""               examples/features.myn
run "types"         ""               examples/types.myn
run "free"          ""               examples/free_test.myn
run "agents"        "failed: 0"      test/args_test.myn
run "time, date"    "failed: 0"      test/time_test.myn

run "mock claude"   "report card"    examples/sample.myn term1
run "async"         "done"           examples/async_test.myn
run "async, gc"     "done"           --gc-stress examples/async_test.myn
run "agent kinds"   ""               examples/agent_test.myn

case $(uname -s) in
  MINGW*|MSYS*|CYGWIN*)
    run "batch file"  "failed: 0"    test/args_test.myn batch
    run "npm shim"    "failed: 0"    test/args_test.myn shim
    ;;
esac

# runtime errors, not crashes: an unknown date() conversion would crash the C library on Windows
fails() {   # fails <name> <text the error must contain> <one line of script>
  printf '%s\n' "$3" > "$tmp/fail.myn"
  "$mynah" --log "$tmp/log" "$tmp/fail.myn" > "$tmp/out" 2>&1
  if [ $? -ne 0 ] && grep -q "$2" "$tmp/out"; then echo "ok      $1"
  else echo "FAILED  $1"; sed 's/^/        /' "$tmp/out"; bad=1; fi
}
fails "date: bad format"       "unknown conversion"  'print(date("%Q"))'
fails "date: before 1970"      "between 1970"        'print(date("%Y", -1))'
fails "timestamp: no year"     "needs a year"        'print(timestamp({"month": 1}))'
fails "timestamp: unknown key" "unknown key"         'print(timestamp({"year": 2026, "minutes": 1}))'
fails "rand: one argument"     "rand(a, b)"          'print(rand(6))'
fails "rand: a > b"            "larger than b"       'print(rand(3, 1))'
fails "rand: not integers"     "integers"            'print(rand(0.5, 2))'
fails "pick: not a list"       "only be used on a list" 'print({"a": 1}.pick())'

# a program that does not exist is an error, not a crash
printf 'agent x = cli {cmd: "no-such-program-here"}\nprint(ask() /* hi */)\n' > "$tmp/missing.myn"
"$mynah" --log "$tmp/log" "$tmp/missing.myn" > "$tmp/out" 2>&1
if [ $? -ne 0 ] && grep -q "cannot run: no-such-program-here" "$tmp/out"; then
  echo "ok      missing program"
else
  echo "FAILED  missing program"; sed 's/^/        /' "$tmp/out"; bad=1
fi

# '--' ends the options: a script whose name starts with '-' runs, and what follows is its arguments
mkdir -p "$tmp/dash"
printf 'print("dash", args())\n' > "$tmp/dash/-d"
case $mynah in /*) abs=$mynah ;; *) abs=$(pwd)/$mynah ;; esac
(cd "$tmp/dash" && "$abs" --log "$tmp/log" -- -d x --log) > "$tmp/out" 2>&1
if grep -q 'dash \["x", "--log"\]' "$tmp/out"; then
  echo "ok      end of options"
else
  echo "FAILED  end of options"; sed 's/^/        /' "$tmp/out"; bad=1
fi

# deep nesting is a compile error, not a crash; nesting within the limit works
nest() {     # nest <name> <depth> <expected exit code> <text the output must contain>
  awk -v n="$2" 'BEGIN { s = ""; for (i = 0; i < n; i++) s = s "("; s = s "1"; for (i = 0; i < n; i++) s = s ")"; print "print(" s ")" }' > "$tmp/nest.myn"
  "$mynah" --log "$tmp/log" "$tmp/nest.myn" > "$tmp/out" 2>&1
  code=$?
  if [ $code -eq "$3" ] && grep -q "$4" "$tmp/out"; then
    echo "ok      $1"
  else
    echo "FAILED  $1 (exit code $code)"; head -c 500 "$tmp/out" | sed 's/^/        /'; bad=1
  fi
}
nest "nesting: 200 levels"    200    0  '^1'
nest "nesting: 100000 levels" 100000 65 'nested too deeply'

# the default log is not opened through a symbolic link (a --log path is)
case $(uname -s) in
  MINGW*|MSYS*|CYGWIN*) ;;
  *)
    mkdir -p "$tmp/link"
    printf 'keep\n' > "$tmp/link/target"
    ln -s "$tmp/link/target" "$tmp/link/s.log"
    printf 'print("hi")\n' > "$tmp/link/s.myn"
    "$mynah" "$tmp/link/s.myn" > "$tmp/out" 2>&1
    if [ "$(cat "$tmp/link/target")" = "keep" ] && grep -q "symbolic link" "$tmp/out"; then
      echo "ok      log: symbolic link"
    else
      echo "FAILED  log: symbolic link"; sed 's/^/        /' "$tmp/out"; bad=1
    fi
    ;;
esac

# input(): an empty line is "", the last line counts without a line break, and the end of input is nil
input_case() {     # input_case <name> <printf format of the input> <expected output, lines joined with |>
  printf "$2" | "$mynah" --log "$tmp/log" test/input_test.myn > "$tmp/out" 2>&1
  got=$(tr -d '\r' < "$tmp/out" | tr '\n' '|')
  if [ "$got" = "$3|" ]; then
    echo "ok      input: $1"
  else
    echo "FAILED  input: $1"; echo "        expected: $3|"; echo "        got:      $got"; bad=1
  fi
}
input_case "empty line"      'a\n\nb\n'  '[a]|[]|[b]|lines: 3|again: nil'
input_case "no last newline" 'a\nb'      '[a]|[b]|lines: 2|again: nil'
input_case "empty input"     ''          'lines: 0|again: nil'
input_case "CRLF"            'a\r\n\r\n' '[a]|[]|lines: 2|again: nil'

exit $bad
