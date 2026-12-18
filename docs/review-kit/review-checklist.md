# General review checklist

Every reviewer works through every section in every round, over the whole change, not only the part that changed
since the last round. For each section give the result with evidence (file:line, a number worked out from the code, a
test name, a command and its output) or write "n/a" with a reason. A section skipped without a word makes the round
NOT GREEN.

Sections 2 to 4 are questions. Answer them for the change at hand. The appendix has worked examples from an embedded
driver.

## 0. Collect all feedback first

- Read every source of feedback, not only the bot you expect:
  - inline review comments (`gh api repos/O/R/pulls/N/comments`)
  - reviews (`pulls/N/reviews`)
  - conversation comments (`issues/N/comments`)
  - linked PRs, for example a docs PR
- Leave out only known noise (coverage bots, size reports, labels). Never filter by author.
- List every thread with its state: unanswered, answered, resolved. Human reviewers first, above all code owners and
  the original author of the code.
- For each answered thread, check that the code really does what the answer says.

## 1. The change stands alone

- Review only the change's own commits against its target branch. A fix that lives in another open PR does not count.
- When several PRs touch the same code, keep a table of shared fixes. For each fix, list every branch with the same
  pattern and check each one (`git grep`).
- Say what happens when the related PRs merge in any order: conflicts, and behaviour that only works with both.

## 2. Worst case over every input and configuration that is accepted

- List every input the change accepts: config options, API parameters, file contents, environment, platform,
  framework, build flags. For each, take the extremes the validation allows, not the values of the test setup.
- Ask for each extreme:
  - Does any unit conversion round to 0 or overflow (time units, ticks, sizes, counters)?
  - Does a delay, buffer or timeout depend on something that changes with the configuration (bus speed, clock,
    page size, network latency)? Use a fixed value, or show why the range is safe.
  - Does an empty, maximal or malformed input reach code that assumes otherwise?
- A configuration that cannot work is either rejected by validation, or the limit is stated in the docs.

## 3. Budget for every limit

- List every limit the code must meet: deadlines, timeouts of the other side, memory, stack, flash, rate limits,
  message sizes, quotas.
- For each one, write the chain from the trigger to the result and add up the worst case:
  - wake-up or scheduling latency
  - transfers and I/O
  - processing
  - sending or committing
- Compare the sum with the limit and give the margin.
- Say when each timer starts. A poll interval adds up to one full interval.

## 4. Who ends every wait

- For each state the code waits in (blocking call, flag, timer, retry, queue), name the event that ends the wait and
  the longest time until it comes.
- A condition that only changes when someone polls it needs a poll for as long as it matters.
- A timeout that is only checked in a loop that may not run is a finding. So is a wait with no end.

## 5. Things that overlap

- Build a matrix of everything that can run or arrive at the same time: user actions, timers, retries, callbacks,
  incoming messages, resets, disconnects, concurrent requests, other threads or tasks.
- For each pair: can B start while A runs? What happens to A's state, its timers and its resources?
- Watch for stored indexes, pointers, iterators, IDs or cached values into data that can be replaced.
- Check every shared field for access from more than one thread or context.

## 6. State before the first data and after every change

For every field the code reads, give its value:

- after a cold start
- after a restart while the outside world keeps its state
- after each kind of reset, error and recovery
- after a disconnect and a reconnect

A value used before its source has arrived is a finding. For every output (sensor, cache, API answer, UI), check what
it shows right after a state change: a fresh value, or "unknown" as the docs say. It must not keep a stale value until
the next regular update.

## 7. Every number and claim in the texts

- Work out every number in the description, docs, comments and review replies again from the code: times, sizes,
  counts, limits, versions. Use the worst path, including combinations of options.
- Every claim of a test or measurement must point to a run that exists. If it was not run, the text says so.
- Docs follow the project's docs rules: the minimal example has only required options, every option is described,
  examples show no forbidden value, index pages stay in step.
- Run a reviewer on the docs PR too.

## 8. Tests for the points above

- Tests at the edges found in sections 2, 5 and 6, not only the happy path.
- Assert exact limits ("interval <= 8 s"), not "it happens at some point".
- A test must fail when the property it names is broken. Check it by breaking the code for a moment (swap two lines,
  remove a guard) and seeing the test fail.
- Hardware or integration runs cover one setup. Name it (board, versions, settings) and claim no more than it shows.

## 9. Standard items

- the project's conventions (AGENTS.md, CLAUDE.md, CONTRIBUTING, linters)
- memory and resource use, cleanup on every error path
- breaking changes and their migration path
- leftovers: unused code, debug output, comments that restate the code
- security: input validation, secrets, permissions
- the description matches the diff, related PRs are named

## Rules for the review loop

- The programmer and the reviewers are never the same agent.
- Each reviewer finding is checked against the code before anyone fixes it.
- The last round before publishing uses fresh reviewers. They get no list of decided points and are not resumed from
  earlier rounds, so they are not anchored on old verdicts.
- A decided point is opened again as soon as a commit touches the code it is about.
- A fix in one branch is checked in every sibling branch (section 1).

## Appendix: worked examples (FUSB302B USB PD driver, December 2026)

Ten internal rounds said GREEN. Then GitHub Copilot and a maintainer found 12 points. Each maps to a section:

| Point | Section |
|---|---|
| A time in the text (2.8 s) was 12.8 s on the worst path | 7, 6 |
| At the slowest bus speed with a multiplexer and a 100 Hz tick, a 24 ms deadline was missed | 2, 3 |
| `pdMS_TO_TICKS(5)` is 0 at a 100 Hz tick. Fixed in one PR, missing in its sibling | 1, 2 |
| Before the source data arrived, answers used a protocol version that was not agreed yet | 6 |
| A keepalive waited on a condition that was polled only once per second | 4 |
| A keepalive could start while another sequence was running | 5 |
| A keepalive kept an index into data that had been replaced | 5 |
| A keepalive meant every 8 s came after up to 9 s because of the poll interval | 3 |
| The minimal docs example had an optional option | 7 |
| A sensor kept a stale value for up to 60 s after a disconnect | 6 |
| A settle delay made of a second bus read got shorter on a faster bus | 2 |
| A maintainer asked for a simpler failure path than the one the PR chose | 0, 7 |
