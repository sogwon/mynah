# Releasing Mynah

The routine for shipping a new version of Mynah. Follow the steps in order; each one ends with a check.

A release touches four places:

| Where | What | Published by |
|---|---|---|
| GitHub release `vX.Y` | Prebuilt `mynah` for Linux x64/arm64, macOS, Windows | CI, when the tag is pushed |
| npm `mynah-node` | Node.js package (`node/`) | `npm publish`, by hand |
| PyPI `mynah-python` | Python package (`python/`) | `twine upload`, by hand |
| sogwon.github.io/mynah | Guide and grammar pages, 30 languages | push to the site repository |

## Version numbers

- The language is `MAJOR.MINOR` (`1.4`). New functions or syntax raise MINOR; a change that breaks existing scripts raises MAJOR.
- The npm and PyPI packages use the same number with `.0` (`1.4.0`). A fix to a package alone raises only its PATCH (`1.4.1`), without a new tag.
- The VS Code extension (`skills/mynah/vscode`) has its own number. Raise it only when the highlighting changes (new keywords or functions): MINOR for new words, PATCH for fixes.

## 1. Make the change on a branch

1. `git switch -c <topic>` from an up-to-date `main`.
2. Change `mynah.c`, and add tests under `test/`.
3. Document it in `docs/guide.md` (how to use it) or `docs/grammar.md` (rules and tables), not both. `README.md` gets a line and a link at most.
4. If the change adds words the editor should highlight, update `skills/mynah/vscode/syntaxes/` and the extension version.

## 2. Raise the version

Change every one of these, in one commit (`Version X.Y: <summary>`):

| File | Line |
|---|---|
| `mynah.c` | the header comment (`Mynah X.Y — ...`) and `#define MYNAH_VERSION "X.Y"` |
| `README.md` | `This is release version X.Y.` |
| `node/package.json` | `"version": "X.Y.0"` |
| `python/pyproject.toml` | `version = "X.Y.0"` |
| `python/mynah/__init__.py` | `__version__ = "X.Y.0"` |

Check: `grep -rnI 'X\.Y' --exclude-dir=.git .` shows all six lines, and nothing still names the old version.

## 3. Check locally

```sh
cc -O2 -Wall -Wextra -Werror -o mynah mynah.c -lm && sh test/check.sh ./mynah
cc -O2 -Wall -Wextra -Werror -DMYNAH_SWITCH_DISPATCH -o mynah-switch mynah.c -lm && sh test/check.sh ./mynah-switch
(cd node && npm test)
(cd python && python3 -m unittest discover -s tests)
./mynah --version          # prints Mynah X.Y
```

## 4. Merge

1. Push the branch and open a pull request.
2. Wait for the `build` workflow to pass on Linux, macOS and Windows (GCC and MSVC).
3. Merge, then update the local `main` (`git switch main && git pull --ff-only`) and delete the branch.

## 5. Tag: publishes the programs

```sh
git tag vX.Y && git push origin vX.Y
```

The `release` job creates the GitHub release `vX.Y` and uploads the programs.

Check: `gh release view vX.Y --json assets -q '.assets[].name'` lists four files: `mynah-linux-arm64.tar.gz`, `mynah-linux-x64.tar.gz`, `mynah-macos.tar.gz`, `mynah-windows-x64.zip`.

## 6. Publish the Node.js package

npm asks for two-factor authentication (a browser link or a 6-digit code), so run this in a terminal of your own, not inside an agent session.

```sh
npm whoami || npm login
cd node && npm publish
```

Check: `npm view mynah-node version` prints `X.Y.0`.

## 7. Publish the Python package

Build in a throwaway virtual environment, outside the repository:

```sh
python3 -m venv /tmp/mynah-release && /tmp/mynah-release/bin/pip install -q build twine
cd python && /tmp/mynah-release/bin/python -m build -o /tmp/mynah-release/dist .
/tmp/mynah-release/bin/twine check /tmp/mynah-release/dist/*
/tmp/mynah-release/bin/twine upload /tmp/mynah-release/dist/*
```

`twine upload` asks for a PyPI API token (starts with `pypi-`). Paste it at the prompt; never put it in a file in the repository.

Check: `curl -s https://pypi.org/pypi/mynah-python/json | python3 -c 'import sys,json; print(json.load(sys.stdin)["info"]["version"])'` prints `X.Y.0`.

## 8. Update the site

The site copies the docs; `docs/` in this repository is the source. In `sogwon.github.io/mynah`:

```sh
node _tools/sync-docs.js            # copy docs/, apply the changed lines to every language, rebuild the pages
```

1. Translate the lines listed in `i18n/pending.json` into each language.
2. `node _tools/sync-docs.js --check` until nothing is left (it then deletes `pending.json`).
3. Homepage text that quotes the guide is updated by the script; other homepage text (`i18n/<lang>.json`) is edited by hand, copied from the docs rather than newly written.
4. Commit and push `master`; GitHub Pages publishes it.

Check: https://sogwon.github.io/mynah/guide.html shows the new section.

## 9. Update this computer

`~/.local/bin/mynah` and `~/.claude/skills/mynah` are links into this repository, so:

```sh
cc -O2 -o mynah mynah.c -lm && mynah --version                 # rebuild the linked program
sh skills/mynah/scripts/install-vscode.sh                       # only if the extension version changed
```

## Checklist

- [ ] Change, tests and docs merged through a pull request with a green `build`
- [ ] Version raised in all six places
- [ ] Tag `vX.Y` pushed; release has four files
- [ ] `npm view mynah-node version` is `X.Y.0`
- [ ] PyPI shows `mynah-python` `X.Y.0`
- [ ] Site synced, `--check` clean, pushed
- [ ] Local `mynah --version` is `X.Y`
