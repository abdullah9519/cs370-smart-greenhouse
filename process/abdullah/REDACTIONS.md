# Redactions in Abdullah's transcripts

The transcripts in `transcripts/` are the raw `.jsonl` session files from
`~/.claude/projects/`, copied with `cp -p`, with **two** exceptions below.
`PROMPTLOG.md` is unchanged.

## What was replaced

| file | line | replaced | with | times |
|---|---|---|---|---|
| `transcripts/b475650c-3ff0-411c-812e-79bc7c31a0d3.jsonl` | 259 | a third party's personal Gmail address (Andrew Roberts, former teammate) | `<redacted-email>` | 2 |
| `transcripts/d2c6e3da-2195-4a1c-80fa-24c8465af4a9.jsonl` | 424, 428, 478, 1301, 1317, 1318, 1319 | the same address, plain | `<redacted-email>` | 17 |
| `transcripts/d2c6e3da-2195-4a1c-80fa-24c8465af4a9.jsonl` | 427 | the same address, written as a regex with an escaped dot | `<redacted-email>` | 2 |
| `transcripts/d2c6e3da-2195-4a1c-80fa-24c8465af4a9.jsonl` | 478, 1301, 1347 | the address's local part on its own, in grep commands | `<redacted>` | 10 |

Nothing else was changed in any file: no other line, no other file, my own
email and machine hostname left as they are.

## Why

This repository is public. The address is a third party's personal email
(not a school address) and appeared only because a tool output in that
session listed the email addresses found while scanning his transcript. It is
not part of my work, and publishing it was not his choice. In `d2c6e3da` it
appears because that is the session that found and redacted it the first
time: the commands and their output name the address. The name "Andrew
Roberts" is left in place; it is already public in `CLAUDE.md`.

## How it was checked

- The 17 other transcript files are byte-identical to the originals.
- In each redacted file, the copy equals the original with exactly the
  substitutions above applied (same number of lines; only the listed lines
  differ).
- Every line of every `.jsonl` file still parses as JSON (19 files, 15,795
  lines).
- Every file was scanned for email addresses. After redaction, the only
  addresses left are mine, school (`colostate.edu`) and noreply addresses,
  and `judsonandrew` appears nowhere.
- The originals in `~/.claude/projects/` are untouched. SHA-256:
  - `b475650c` original: `0bd884c4b66142bc7add537d4195990786d3fb18784fd1456a47aa1ad834323b`
  - `b475650c` redacted copy: `9aa8c1e5f5658f24b227a409a5970cc4ab0483c3b5a9a62b75a52811fde18f3f`
  - `d2c6e3da` original: `bb3f2bfec7334527a7d12beb3869f740cb67058db98f044e26a63349a1512e3b`
  - `d2c6e3da` redacted copy: `5867fcf7790437da2ec204fa45c004dddd8dc491c485a0a55336cea241bd3db0`

The unredacted original is available to the instructor on request.
