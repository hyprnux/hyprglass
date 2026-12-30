# Contributing

The rules for the README, commits, the GPU cost, code review and pull requests. Branches and what to target are also in the [README](README.md#contributing).

## README rule

The README is the shop window of the plugin. It says what the plugin does, how to install it, how to use and configure it, which Hyprland versions it supports and its license.

- Usage only: commands and examples over prose
- Implementation details go to developer documentation under `docs/`, linked from the README: thresholds, how a value is measured, cost in GPU passes, `hyprctl hyprglass stats` counters, test bench, build internals
- An option row in a table is short: about 12 words, plus the range in parentheses like the rows around it
- A new option ships with its README row and, when it needs more than a few lines, its `docs/` page, in the same pull request

## Commits

Conventional Commits, checked by commitlint (`config-conventional`, see `.commitlintrc.yml`) on every pull request.

- The subject is at most 72 columns (commitlint refuses a longer one), lower case, no final period. Write the effect a user sees: it becomes the changelog line. Details go in the body
- `feat`, `fix` and `perf` are for changes users see: on a `hyprland-X.Y` branch they cut a release (`feat` a minor one, `fix` and `perf` a patch, a breaking change a major one; `build` cuts a patch too). `docs`, `chore`, `refactor`, `test` and `ci` do not
- One commit per subject. Squash fix-ups into the commit they fix before asking for a review
- `(#NN)` in the subject only names an existing issue
- No ticket or card numbers from private trackers
- No `Co-Authored-By` trailer and no tool-attribution line

## GPU cost

The plugin runs inside the compositor, on every frame: its GPU cost is the first thing a change is judged on. A change that touches rendering is measured before and after, on the same scene, and the numbers go in the pull request description.

```bash
hyprctl hyprglass stats reset    # zero the counters, then run the scene
hyprctl hyprglass stats          # read them
```

- Same scene for both builds: same windows, same monitor, same refresh rate, and nothing else loading the GPU
- Still screen: nothing moves for a minute. The `frames` counter must stop rising; one that keeps rising is a redraw loop
- Moving scene: a window or a video moving behind the glass. Compare, per frame, `blur_pass`, `sampled_mpx`, `glass_mpx`, the resamples (`win_miss`, `layer_miss`, `sub_miss`) and any counter the change adds
- `hg.config({ debug = { timers = true } })` adds the GPU time of each stage
- With the new option off, the counters match the build before the change

The counters are described in [docs/diagnostics.md](docs/diagnostics.md).

## Code review before a pull request

Review the whole diff against these, in this order:

1. Correctness and edge cases: several monitors, fractional scale, a rotated monitor, a surface at the screen edge, a surface destroyed while it is drawn
2. GPU cost: extra passes, sampled area, resamples, frames redrawn at rest, memory per surface
3. No work while the option is off
4. Config compatibility: defaults unchanged, an existing config renders as before
5. Tests: `make test`, `make test-contrast` and `make test-sampling` pass, and new maths comes with its test
6. README and docs follow the README rule
7. The commit subject follows the commit rules
8. The whole diff, read once more

## Pull requests

- Target the newest `hyprland-X.Y` branch for fixes and features; target `main` only for hyprland-git compatibility
- Title: short, in the form of a commit subject
- Description: what changed, why, how it was checked, and the points that need the reviewer's attention
- GPU before and after: the counters of both builds on the same scene, in the description. A change that cannot touch rendering says so
- The code review above is done
- README and docs follow the README rule, and every path and link they cite exists in the repository
- Nothing from your own machine or from private tooling: no local paths, no personal names, no secrets
- Read the whole diff before opening the pull request, and again before asking for the merge
- Pull requests are merged with a merge commit, never squashed
