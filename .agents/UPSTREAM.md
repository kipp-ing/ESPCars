# Upstream review skills

Source: https://github.com/esphome/esphome, branch `dev`.
Commit: `884448b9ff45dc98ecaa1ec7c6fd701fb8623f4b`
Commit date: `2026-12-05T09:46:37-06:00`
Date vendored: `2026-12-06`

The 8 vendored directories are byte-identical upstream copies:

- `code-review`
- `silent-failure-review`
- `component-codegen`
- `config-validation`
- `component-tests`
- `embedded-memory`
- `automations`
- `breaking-changes`

The 4 excluded skills remain classified and watched by their Git tree hashes:

- `hardware-test`: Large upstream board scripts compete with ESPCars selftest.py/verify.py, MAC identity and bench locking.
- `display-test`: Requires hardware-test/scripts; ESPCars has no displays.
- `mipi-display-review`: ESPCars has no displays.
- `pr-workflow`: Targets esphome/esphome dev and its PR template; AGENTS.md governs ESPCars PRs.

`.claude/skills` points to `../.agents/skills`; local `espcars-*` adaptations
live beside the upstream copies. Never edit vendored files directly.

To bump: use a clean upstream checkout and review new skills. In `.agents/upstream.json`,
add the name to `vendored` as `{}` or to `excluded` with a reason, then update
with `python script/vendor_skills.py update --from <checkout>`,
then `python script/vendor_skills.py verify`, then review the entire bump
(including the license, exclusions, reference mappings and skill frontmatter).
`verify` blocks offline; `drift` is report-only and has a total 15-second network
deadline. Set `ESPCARS_SKILLS_OFFLINE=1` to skip remote drift in an offline sandbox.

Under the ESPHome License, non-C++ ESPHome files, including these Markdown
skills, are MIT licensed. The MIT notice below is verbatim from upstream `LICENSE`.

## MIT License

Copyright (c) 2019 ESPHome

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
