# Distributed Document System — Runbook

This guide shows how to build, run, and use the system (Name Server, Storage Server, and Client), with copy-paste commands and expected outputs.

- OS: Linux
- Shell: bash
- Language: C (gcc, make)

## 1) Build

```bash
make
```

Artifacts (created in `bin/`):
- `bin/nm` — Name Server
- `bin/ss` — Storage Server
- `bin/client` — Interactive client
- `bin/test_driver` — Non-interactive test harness (optional)

## 2) Start the servers and the client

Open 3 terminals in the project root.

### Terminal A — Name Server (NM)

```bash
bin/nm 5000 nm_data
```

- 5000 is the NM listening port
- `nm_data` is the directory where NM persists its state

You should see a line like: `NM listening on port 5000` in `nm.log`.

### Terminal B — Storage Server (SS)

```bash
bin/ss 127.0.0.1 5000 6000 ss_data
```

- `127.0.0.1 5000` points to the Name Server (host and port)
- `6000` is the SS listening port for data requests
- `ss_data` is the directory where SS stores files (and one-step undo snapshots)

You should see a line like: `SS listening on 6000` in `ss.log`.

### Terminal C — Client

```bash
bin/client 127.0.0.1 5000
```

- Enter your username when prompted, e.g. `user1`.

Prompt looks like this:

```
Enter username: user1
Connected to NM. Enter commands (VIEW, READ, CREATE, WRITE, UNDO, INFO, DELETE, STREAM, LIST, ADDACCESS, REMACCESS, EXEC, QUIT).
> 
```

## 3) Core commands and expected outputs

Notes:
- Client responses are shown exactly as the CLI prints them.
- Errors appear as lines starting with `ERR ...`.

### 3.1 View files

List your visible files:
```bash
> VIEW
```
Example output (filenames only):
```
mouse.txt
```

List all files in the system:
```bash
> VIEW -a
```

Detailed view (table-like) of your files:
```bash
> VIEW -l
```
Example output:
```
---------------------------------------------------------
| Filename   | Words | Chars | Last Access        | Owner |
---------------------------------------------------------
| mouse.txt  |    12 |    60 | 2025-10-10 14:32   | user1 |
---------------------------------------------------------
```

All files with details:
```bash
> VIEW -al
```

### 3.2 Create a file

```bash
> CREATE doc.txt
```
Expected:
```
File Created Successfully!
```
The new file appears in subsequent `VIEW` outputs.

### 3.3 Read a file

```bash
> READ doc.txt
```
Expected: full content of `doc.txt` (empty if newly created).

### 3.4 Write to a file (per-sentence locking)

Start editing sentence index `0`:
```bash
> WRITE doc.txt 0
```
The client enters a write sub-prompt:
```
Enter edits as '<word_index> <text>' per line. End with ETIRW.
write> 
```
Insert words at the beginning (word index 0 or 1 both work to start):
```
write> 1 Im just a mouse.
write> ETIRW
```
Expected completion output:
```
Write successful
```
Read file back:
```bash
> READ doc.txt
```
Example:
```
Im just a mouse.
```
Append a second sentence by editing sentence index `1`:
```bash
> WRITE doc.txt 1
write> 1 I dont like PNS
write> ETIRW
```
Read again:
```bash
> READ doc.txt
```
Example:
```
Im just a mouse. I dont like PNS
```

Out of range sentence index:
```bash
> WRITE doc.txt 5
```
Expected:
```
ERR 8 Sentence index out of range.
```

If another user tries to edit the same sentence concurrently:
```
ERR 7 Sentence locked
```

### 3.5 Undo (one step)

```bash
> UNDO doc.txt
```
Expected:
```
Undo Successful!
```
If nothing to undo:
```
ERR 6 No undo
```

### 3.6 Info (metadata)

```bash
> INFO doc.txt
```
Example output:
```
File: doc.txt
Owner: user1
Created: 2025-10-10 14:21:00
Last Modified: 2025-10-10 14:32:02
Size: 52 bytes
Last Accessed: 2025-10-10 14:33:11 by user1
Access:
  user1 (RW)
```

### 3.7 Delete (owner only)

```bash
> DELETE doc.txt
```
Expected:
```
File deleted successfully!
```
If you’re not the owner:
```
ERR 4 Owner only
```

### 3.8 Stream a file (word-by-word)

```bash
> STREAM doc.txt
```
Example output (each word per line; ~0.1s delay on the server side):
```
Im
just
a
mouse.
I
dont
like
PNS
```
If the SS disconnects mid-stream:
```
ERR 9 Storage server unavailable during streaming.
```

### 3.9 List users

```bash
> LIST
```
Example output:
```
user1
user2
```

### 3.10 Access control

Grant read to another user:
```bash
> ADDACCESS -R doc.txt user2
```
Expected:
```
Access granted successfully!
```
Upgrade to read+write:
```bash
> ADDACCESS -W doc.txt user2
```
Revoke access:
```bash
> REMACCESS doc.txt user2
```
Expected:
```
Access removed successfully!
```
Owner cannot remove their own access:
```
ERR 4 Owner cannot remove their own access.
```

### 3.11 Execute a file on NM

If `script.txt` contains:
```
echo "Running diagnostics..."
ls
echo "Done!"
```
Run:
```bash
> EXEC script.txt
```
Example output:
```
Running diagnostics...
A.txt
B.txt
Done!
```
If invalid command inside the file:
```
sh: 1: xyzabc: not found
```

## 4) Optional: automated test runner

We also include a small non-interactive test harness that starts a test NM/SS and verifies a few operations.

```bash
# Build first
make

# Run tests (uses ports 5800 and 6800 by default)
tests/run_tests.sh
```

If ports are busy, override them:
```bash
NM_PORT=5900 SS_PORT=6900 tests/run_tests.sh
```

## 5) Troubleshooting

- Connection refused
  - Make sure NM and SS are running and the ports are correct in the `client` command.
- Nothing shows up in VIEW after CREATE
  - Re-run VIEW; check logs `nm.log` and `ss.log`; ensure SS successfully registered to NM on startup.
- Streaming stops abruptly
  - The SS may have disconnected; the client will print an `ERR ...` line.
- Reset environment
  - Stop NM/SS, remove `nm_data/` and `ss_data/`, and start again.

## 6) Notes

- Sentence index is 0-based; sentence ends in `.`, `!`, or `?`.
- During WRITE, you can apply multiple edits before `ETIRW`.
- ACLs are enforced at the NM. Owner always has RW.
- One-step UNDO per file.
- Logging: see `nm.log`, `ss.log`.
