# Redactions in Abdullah's transcripts

The transcripts in `transcripts/` are the raw `.jsonl` session files from
`~/.claude/projects/`, copied with `cp -p`, with **one** exception below.
`PROMPTLOG.md` is unchanged.

## What was replaced

| file | line | replaced | with | times |
|---|---|---|---|---|
| `transcripts/b475650c-3ff0-411c-812e-79bc7c31a0d3.jsonl` | 259 | a third party's personal Gmail address (Andrew Roberts, former teammate) | `<redacted-email>` | 2 |

Nothing else was changed in any file: no other line, no other file, my own
email and machine hostname left as they are.

## Why

This repository is public. The address is a third party's personal email
(not a school address) and appeared only because a tool output in that
session listed the email addresses found while scanning his transcript. It is
not part of my work, and publishing it was not his choice.

## How it was checked

- The 13 other transcript files are byte-identical to the originals.
- In the redacted file, the copy equals the original with exactly this
  substitution applied (same number of lines; only line 259 differs).
- Every line of every `.jsonl` file still parses as JSON (12,341 lines).
- The original in `~/.claude/projects/` is untouched. SHA-256:
  - original: `0bd884c4b66142bc7add537d4195990786d3fb18784fd1456a47aa1ad834323b`
  - redacted copy: `9aa8c1e5f5658f24b227a409a5970cc4ab0483c3b5a9a62b75a52811fde18f3f`

The unredacted original is available to the instructor on request.
