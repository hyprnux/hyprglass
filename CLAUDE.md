# CLAUDE.md

**GPU cost is the first priority of this plugin.** It runs inside the compositor, on every frame. Every change is reviewed for a GPU regression and measured before and after on the same scene; the numbers go in the pull request description.

Read and follow [CONTRIBUTING.md](CONTRIBUTING.md): the README rule, the commit conventions, the GPU measure, the code review criteria and the pull request checklist.

@CONTRIBUTING.md

## Measure the GPU cost, before and after

1. Same scene for both builds, nothing else loading the GPU
2. `hyprctl hyprglass stats reset`, run the scene, `hyprctl hyprglass stats`
3. Still screen: the `frames` counter must stop rising
4. Something moving behind the glass: compare, per frame, `blur_pass`, `sampled_mpx`, `glass_mpx` and the resamples (`win_miss`, `layer_miss`, `sub_miss`)
5. `hg.config({ debug = { timers = true } })` adds the GPU time of each stage
6. With the new option off, the counters match the build before the change

## Review the code before a pull request

1. Correctness and edge cases
2. GPU cost: extra passes, sampled area, resamples, frames redrawn at rest, memory per surface
3. No work while the option is off
4. Config compatibility: defaults unchanged
5. Tests: `make test`, `make test-contrast`
6. README and docs follow the README rule
7. Commit subject
8. The whole diff, read once more
