# File read guard

`read` returns file content to the model, so one call on a large file can
fill the context window on its own — `third_party/nlohmann/json.hpp` is
about 25 000 lines, and a minified bundle is one line of several megabytes.
The guard caps how much source content a single call may return, in lines
and in bytes, and tells the agent how to ask for less.

## Behaviour

A call is a **whole-file read** when `line_from` and `line_to` are both 0
(their defaults). Any other call is a **range read**.

| Request | File size | Result |
|---------|-----------|--------|
| whole file | within both limits | the content, `truncated: false` |
| whole file | over `max_lines` or `max_bytes` | refused, no content: `outline` + `hint` when the hook yields one, otherwise `error` + `hint` |
| range | within both limits | exactly the requested lines |
| range | over `max_lines` or `max_bytes` | the lines that fit, `truncated: true`, `next_line` |

A call is cut by whichever limit binds first. `max_lines` bounds the number
of lines; `max_bytes` bounds the source bytes represented by the returned
lines, including original line endings, because the line limit alone does
not bound context. Line-number prefixes and a newline added to an
unterminated final line are rendering overhead and do not count toward the
byte limit. A range read stops at the last line that fits; when a single
line is over the limit on its own, its beginning is returned instead of
nothing, cut on a UTF-8 character boundary so the result is always valid
UTF-8, and the hint says the line itself was cut. For whole-file reads, the
source byte size comes from the file's directory entry.

A whole-file read over either limit is refused rather than truncated: a
truncated body still costs the whole limit in context and the agent has to
re-read anyway. The refusal names the exact `line_from`/`line_to` values to
retry with, so the follow-up call is cheap.

A path that is not a regular file (a directory, a device) and a range whose
`line_to` precedes its `line_from` are rejected without reading anything.

## The outline hook

When a whole-file read is refused, `read` calls the configured outline hook
and returns its output as `outline`. The hook is an external command that
prints a structural summary of a file — signatures with line numbers, no
bodies:

```json
"file_read": {
  "outline_command": ["ast-outline", "outline", "{path}"]
}
```

`{path}` in any argument is replaced by the file path; when no argument
contains it, the path is appended as the last argument. The command runs
through the same `execvp()`-based runner as `exec`: no shell, so pipes and
redirection do not work, and the executable must be on `PATH` or given as an
absolute path.

A non-zero exit code, a timeout, or empty output all mean "no outline": the
response then carries the chunked-read hint alone. A command that cannot be
resolved when the CLI starts is ignored entirely, so the guard never depends
on an external tool being installed.

### Files the hook does not know

Outline tools usually exit 0 and print a *note* rather than failing when a
file's type is unsupported — `ast-outline` prints `# note: no files found
matching supported extensions: [...]` on stdout in text mode, or a JSON
`{"error": {"notes": [...]}}` payload with `--json`. `read` recognises both
shapes (plus empty output) and treats them as "no outline", so an unsupported
file gets the plain chunked-read hint instead of a misleading outline. The
supported set is the hook's own: `ast-outline` covers source, Markdown, HTML,
CSS, YAML and similar, but not `.txt`, `.log`, `.json`, `.csv` or binaries.

## Configuration

```json
"file_read": {
  "max_lines": 1000,
  "max_bytes": 65536,
  "outline_command": ["ast-outline", "outline", "{path}"],
  "outline_timeout_seconds": 10
}
```

| Key | Default | Meaning |
|-----|---------|---------|
| `max_lines` | `1000` | Lines a single read may return. `0` disables the line limit. |
| `max_bytes` | `65536` | Source bytes a single read may return; line-number prefixes and other rendering overhead are excluded. `0` disables the byte limit. |
| `outline_command` | `[]` | Outline hook command. Empty = no hook. |
| `outline_timeout_seconds` | `10` | Wall-clock timeout for the hook. |

Outline output is capped at 16 KiB, so a runaway hook cannot become the
context problem the guard exists to prevent.
