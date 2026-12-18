# Review kit

- `review-checklist.md`: general checklist, sections 0 to 9, plus loop rules and worked examples.
- `reviewer-prompt.md`: prompt for one fresh reviewer agent. Placeholders are filled by the script.
- `mk-review.sh <worktree> <base> <pr-text-file> [threads-file] [context]`: prints the filled prompt.

Use: gather all threads first (checklist section 0) into a threads file, build the prompt, start a NEW agent with it
(never resume an old reviewer for the final round), and loop: fix, then fresh review, until GREEN.

Project-specific checklists can extend this one, for example
the FUSB302B driver checklist in its bench folder.
