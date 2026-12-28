# Releasing Mynah

The routine for shipping a new version of Mynah. Follow the steps in order; each one ends with a check.

A release touches four places:

| Where | What | Published by |
|---|---|---|
| GitHub release `vX.Y` | Prebuilt `mynah` for Linux x64/arm64, macOS, Windows | CI, when the tag is pushed |
| npm `mynah-node` | Node.js package (`node/`) | the `publish` workflow, when the tag is pushed |
| PyPI `mynah-python` | Python package (`python/`) | the `publish` workflow, when the tag is pushed |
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

## 5. Tag: publishes the programs and the packages

```sh
git tag vX.Y && git push origin vX.Y
```

The tag starts two workflows:

- `build`: its `release` job creates the GitHub release `vX.Y` and uploads the programs.
- `publish`: checks that `node/package.json`, `python/pyproject.toml` and `python/mynah/__init__.py` all say `X.Y.0`, runs the package tests, and publishes to npm and PyPI. A version already on a registry is skipped, so a rerun is safe.

Check:

- `gh run list --workflow publish --limit 1` shows success.
- `gh release view vX.Y --json assets -q '.assets[].name'` lists four files: `mynah-linux-arm64.tar.gz`, `mynah-linux-x64.tar.gz`, `mynah-macos.tar.gz`, `mynah-windows-x64.zip`.
- `npm view mynah-node version` prints `X.Y.0` (a new version can take a few minutes to show).
- `curl -s https://pypi.org/pypi/mynah-python/json | python3 -c 'import sys,json; print(json.load(sys.stdin)["info"]["version"])'` prints `X.Y.0`.

A fix to a package alone (`X.Y.1`): raise its version, merge, then run `publish` by hand (`gh workflow run publish`). No tag.

## 6. If the publish workflow fails

The workflow holds no token: npm and PyPI trust it through OpenID Connect ("trusted publishing"). An error that says the publisher is not trusted, or `ENEEDAUTH` / `invalid-publisher`, means the registry setting below is missing or names a different file or environment.

One-time setting on each registry (signed in as the package owner):

| Registry | Where | Values |
|---|---|---|
| npm | npmjs.com → `mynah-node` → Settings → Trusted publishing → GitHub Actions | owner `sogwon`, repository `mynah`, workflow `publish.yml`, environment `release` |
| PyPI | pypi.org → `mynah-python` → Manage → Publishing → GitHub | owner `sogwon`, repository `mynah`, workflow `publish.yml`, environment `release` |

Once both work, turn off token publishing: npm package Settings → Publishing access → "Require two-factor authentication and disallow tokens"; PyPI account → API tokens → remove the old tokens.

### Publishing by hand

Use only when the workflow cannot run. Run these in a terminal of your own: both registries ask a person to confirm.

npm (the account uses a passkey; there is no 6-digit code):

```sh
npm whoami || npm login --auth-type=web
cd node && npm publish --auth-type=web
```

- npm shows the "Authenticate your account at" link only when it runs in a real terminal. Run without one (an agent's background shell, a pipe), it fails with `EOTP` instead; wrapping it as `script -q /dev/null npm publish --auth-type=web --browser=false` gives it one.
- npm refuses to publish from an account without two-factor authentication (`E403`); do not turn it off.
- A login made before two-factor authentication was turned on again also ends in `EOTP`: `npm logout`, then log in again.

PyPI: uploads use an API token (starts with `pypi-`), not the account login, so a lost login authenticator does not block a release if a token exists.

```sh
python3 -m venv /tmp/mynah-release && /tmp/mynah-release/bin/pip install -q build twine
cd python && /tmp/mynah-release/bin/python -m build -o /tmp/mynah-release/dist .
/tmp/mynah-release/bin/twine check /tmp/mynah-release/dist/*
/tmp/mynah-release/bin/twine upload /tmp/mynah-release/dist/*
```

Paste the token at the `twine upload` prompt; never put it in a file in the repository or in a chat. A token that was shown anywhere else must be removed on PyPI afterwards.

Keep the recovery codes for both accounts in the password manager. A one-time-code key stored in Bitwarden on a free plan shows no codes: open the item, copy the key from the authenticator field, and add it to another authenticator app (the macOS Passwords app, Bitwarden Authenticator, Google Authenticator).

## 7. Update the site

The site copies the docs; `docs/` in this repository is the source. In `sogwon.github.io/mynah`:

```sh
node _tools/sync-docs.js            # copy docs/, apply the changed lines to every language, rebuild the pages
```

1. Translate the lines listed in `i18n/pending.json` into each language.
2. `node _tools/sync-docs.js --check` until nothing is left (it then deletes `pending.json`).
3. Homepage text that quotes the guide is updated by the script; other homepage text (`i18n/<lang>.json`) is edited by hand, copied from the docs rather than newly written.
4. A pending line that must stay identical to English (a code example such as `agent agy = antigravity`, like the `gemini` line before it) is removed from `pending.json` by hand; `--check` counts a line as translated only when it differs from English. The Korean pages write agent names in Hangul (`agent 제미니 = gemini`), so translate those there.
5. Raise the version shown on the site: `index.html` (`"version"`, `LLM INTERPRETER · vX.Y`, the footer), `_tools/seo.js` (`version`) and `_tools/build-docs.js` (the footer), then run `node _tools/sync-docs.js` again to rebuild the pages. Also keep "about N lines" in `README.md` and the homepage (`perf_p`) close to `wc -l mynah.c`.
6. Commit and push `master` after the tag is released; GitHub Pages publishes it.

Check: https://sogwon.github.io/mynah/guide.html shows the new section.

## 8. Update this computer

`~/.local/bin/mynah` and `~/.claude/skills/mynah` are links into this repository, so:

```sh
cc -O2 -o mynah mynah.c -lm && mynah --version                 # rebuild the linked program
sh skills/mynah/scripts/install-vscode.sh                       # only if the extension version changed
```

## Checklist

- [ ] Change, tests and docs merged through a pull request with a green `build`
- [ ] Version raised in all six places
- [ ] Tag `vX.Y` pushed; release has four files
- [ ] `publish` workflow green
- [ ] `npm view mynah-node version` is `X.Y.0`
- [ ] PyPI shows `mynah-python` `X.Y.0`
- [ ] Site synced, `--check` clean, version on the site raised, pushed
- [ ] Local `mynah --version` is `X.Y`
