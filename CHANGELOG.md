# Changelog - Critical Bug Fixes and Improvements

## Overview
This document details the critical fixes implemented to align the system with the project specification and provides manual testing instructions for each fix.

## LATEST FIX: File Discovery & Synchronization System ✅

### Problem
**CRITICAL**: Files created on storage servers were completely invisible to the Name Server after restart. This caused a total disconnect between actual files on disk and what the NM knew about.

### Root Cause
- Storage servers only sent their port during registration, not file inventory
- NM had no way to discover existing files on SS
- File-to-server mappings lost on restart
- Created files effectively "disappeared" from system view

### Solution Implemented
1. **SS File Discovery**: Storage servers now scan their `files/` directory on startup
2. **File List Reporting**: SS sends complete file inventory during registration via `SYNC_FILES` protocol
3. **NM File Import**: Name server receives file lists and creates metadata for all discovered files
4. **Automatic Persistence**: All mappings saved immediately to prevent data loss
5. **Multi-SS Support**: Handles files replicated across multiple storage servers

### Testing the Fix
```bash
# Create file directly on SS filesystem
echo "Test" > ss_data_1/files/existing_file.txt

# Start system
bin/nm 5000 nm_data &
bin/ss 127.0.0.1 5000 6001 ss_data_1 &

# Check NM logs - should see:
# [INFO] SS 127.0.0.1:6001 syncing 1 files
# [INFO] Discovered file from SS: existing_file.txt

# Verify in client
bin/client 127.0.0.1 5000
> VIEW
# Expected: existing_file.txt is visible!

> READ existing_file.txt  
# Expected: Shows "Test" content
```

### Files Modified
- `src/ss/ss_state.c`: Added directory scanning and file discovery
- `src/ss/ss_state.h`: Added `ss_list_all_files()` function
- `src/ss/main.c`: Enhanced registration to send file inventory
- `src/nm/main.c`: Added `SYNC_FILES` protocol handler

### Documentation
See [docs/FILE_SYNC_FIX.md](docs/FILE_SYNC_FIX.md) for complete technical details.

---

---

## 1. UNDO Snapshot Logic Fix ✅

### Problem
- UNDO was capturing the NEW state after modification instead of the OLD state
- Result: UNDO did nothing (reverted to the already-modified version)

### Solution
- Now captures OLD content BEFORE any modifications begin
- Undo stack is pushed right after acquiring sentence lock
- Correctly restores previous state when UNDO is called

### Manual Testing Steps
```bash
# 1. Start the system
bin/nm 5000 nm_data &
bin/ss 127.0.0.1 5000 6001 ss_data_1 &
bin/client 127.0.0.1 5000

# 2. Create a file and write content
> CREATE test_undo.txt
> WRITE test_undo.txt 0
write> 1 Hello world
write> ETIRW

> READ test_undo.txt
# Expected: "Hello world"

# 3. Modify the file
> WRITE test_undo.txt 0
write> 2 MODIFIED
write> ETIRW

> READ test_undo.txt
# Expected: "Hello MODIFIED world"

# 4. Test UNDO
> UNDO test_undo.txt
# Expected: "Undo Successful!"

> READ test_undo.txt
# Expected: "Hello world" (reverted to original)
# Before fix: Would show "Hello MODIFIED world" (broken)
```

---

## 2. Single-Level UNDO Implementation ✅

### Problem
- System allowed unlimited undo depth (stack of multiple changes)
- Spec requires: "Only one undo operation for a file needs to be supported"

### Solution
- Clear entire undo stack before each WRITE operation
- Maintain only the most recent change

### Manual Testing Steps
```bash
# 1. Create file with multiple modifications
> CREATE multi_undo.txt
> WRITE multi_undo.txt 0
write> 1 First change
write> ETIRW

> WRITE multi_undo.txt 0
write> 2 Second change
write> ETIRW

> WRITE multi_undo.txt 0
write> 3 Third change
write> ETIRW

> READ multi_undo.txt
# Expected: "First Second Third change"

# 2. Test single UNDO
> UNDO multi_undo.txt
> READ multi_undo.txt
# Expected: Reverts only the LAST write (Third change removed)
# Result: "First Second change"

# 3. Try second UNDO
> UNDO multi_undo.txt
# Expected: "No undo" error (only one level maintained)
```

---

## 3. Word Index Validation ✅

### Problem
- No validation of word indices in WRITE command
- Negative or out-of-range indices caused undefined behavior

### Solution
- Validates word index must be `>= 0` and `<= word_count + 1`
- Returns `ERR_RANGE` error for invalid indices

### Manual Testing Steps
```bash
# 1. Create a file with known content
> CREATE index_test.txt
> WRITE index_test.txt 0
write> 1 One Two Three
write> ETIRW

> READ index_test.txt
# Expected: "One Two Three" (3 words)

# 2. Test negative index
> WRITE index_test.txt 0
write> -1 INVALID
write> ETIRW
# Expected: ERROR "Word index out of range"

# 3. Test out-of-range index
> WRITE index_test.txt 0
write> 10 INVALID
write> ETIRW
# Expected: ERROR "Word index out of range" (only 3 words, max valid = 4)

# 4. Test valid boundary cases
> WRITE index_test.txt 0
write> 0 Zero
write> ETIRW
# Expected: Success - "Zero One Two Three"

> WRITE index_test.txt 0
write> 5 Five
write> ETIRW
# Expected: Success - appends at end
```

---

## 4. Last Modified Timestamp Updates ✅

### Problem
- `last_modified` timestamp never updated after WRITE or UNDO
- Always showed creation time regardless of modifications

### Solution
- Added `update_last_modified()` helper function
- Called after successful WRITE and UNDO operations
- Properly persisted in enhanced metadata format

### Manual Testing Steps
```bash
# 1. Create a file
> CREATE timestamp_test.txt
> INFO timestamp_test.txt
# Note the "Created" and "Last Modified" times (should be same initially)

# 2. Wait a few seconds, then modify
> WRITE timestamp_test.txt 0
write> 1 Modified content
write> ETIRW

# 3. Check timestamps again
> INFO timestamp_test.txt
# Expected: "Last Modified" should be newer than "Created"
# Before fix: Both times would be identical

# 4. Test with UNDO
> UNDO timestamp_test.txt
> INFO timestamp_test.txt
# Expected: "Last Modified" updates again to current time

# 5. Test persistence across restart
# Kill and restart NM
> INFO timestamp_test.txt
# Expected: Last Modified timestamp preserved (not reset to creation time)
```

---

## 5. EXEC Command Parsing Fix ✅

### Problem
- EXEC split commands on sentence delimiters (. ! ? ;)
- Broke commands containing punctuation like `echo "Done!"`

### Solution
- Changed to newline-based command splitting only
- Proper shell command execution

### Manual Testing Steps
```bash
# 1. Create a file with shell commands containing punctuation
> CREATE exec_test.txt
> WRITE exec_test.txt 0
write> 1 echo "Hello World!"
write> ETIRW

# Before fix: Would split at "!" and break the command

# 2. Test EXEC
> EXEC exec_test.txt
# Expected output: Hello World!
# Before fix: Syntax error or truncated output

# 3. Test with complex commands
> CREATE exec_complex.txt
> WRITE exec_complex.txt 0
write> 1 echo "Test 1." echo "Test 2!"
write> ETIRW

> EXEC exec_complex.txt
# Expected: Both commands execute properly
# "Test 1. echo Test 2!"
# Before fix: Would treat period as command separator

# 4. Test with multiline commands
> CREATE exec_multiline.txt
> WRITE exec_multiline.txt 0
write> 1 echo "Line 1"
write> 2 echo "Line 2"
write> 3 ls -la
write> ETIRW

> EXEC exec_multiline.txt
# Expected: Each newline-separated command executes
```

---

## 6. Terminal Logging Visibility ✅

### Problem
- Name Server only logged to file, no terminal output
- Spec requires: "NM should display relevant messages indicating status"

### Solution
- `vlog_write()` now outputs to both file AND terminal
- INFO messages → stdout
- ERROR messages → stderr

### Manual Testing Steps
```bash
# 1. Start NM in foreground (not background)
bin/nm 5000 nm_data

# Expected: See log messages like:
# [INFO] NM listening on port 5000
# [INFO] Storage Server registered from 127.0.0.1:6001

# 2. In another terminal, start SS
bin/ss 127.0.0.1 5000 6001 ss_data_1

# Expected in NM terminal:
# [INFO] SS connection from 127.0.0.1:XXXXX
# [INFO] REGISTER_SS 6001

# 3. Connect client and perform operations
bin/client 127.0.0.1 5000
> CREATE visible_test.txt

# Expected in NM terminal:
# [INFO] CREATE visible_test.txt by <username>
# [INFO] File created successfully

# Before fix: No terminal output visible
```

---

## 7. File Metadata Persistence ✅

### Problem
- ACLs, timestamps, word/char counts lost on NM restart
- Only filename, owner, and server info persisted

### Solution
- Enhanced persistence format: `name|owner|words|chars|created|modified|last_access|last_accessor|servers|acl`
- Backward compatible with old format
- User sessions also persist in `sessions.dat`

### Manual Testing Steps
```bash
# 1. Create file with permissions and modifications
> CREATE persist_test.txt
> WRITE persist_test.txt 0
write> 1 Test persistence of metadata
write> ETIRW

> ADDACCESS -W persist_test.txt user2

> INFO persist_test.txt
# Note all metadata: words, chars, timestamps, ACL, last accessor

# 2. Kill NM (Ctrl+C)
# 3. Restart NM
bin/nm 5000 nm_data

# 4. Reconnect client and check
> INFO persist_test.txt
# Expected: ALL metadata preserved including:
# - Word count
# - Character count
# - Created timestamp
# - Modified timestamp
# - Last access time
# - Last accessor username
# - ACL entries (user2 with write access)

# Before fix: Only filename and owner would remain
```

---

## 8. LIST Command User Tracking ✅

### Problem
- LIST showed all users who ever registered
- Should show only currently logged-in users

### Solution
- LIST now displays only active/online users with login times
- USERS command shows comprehensive view (active + all registered)

### Manual Testing Steps
```bash
# Terminal 1: User 1
bin/client 127.0.0.1 5000
# Login as: user1

# Terminal 2: User 2
bin/client 127.0.0.1 5000
# Login as: user2

# In Terminal 1 (user1):
> LIST
# Expected output:
# user1 (online since: 2025-11-18 20:30:15)
# user2 (online since: 2025-11-18 20:30:45)

# Close Terminal 2 (user2 disconnects)

# In Terminal 1 (user1):
> LIST
# Expected: Only user1 shown (user2 logged out)

> USERS
# Expected: Shows both sections:
# === ACTIVE USERS ===
# [ACTIVE] user1 (logged in: 2025-11-18 20:30:15)
# 
# === ALL REGISTERED USERS ===
# user1 ...
# user2 ... (shows even though logged out)
```

---

## 9. Yellow Command Highlighting Removal ✅

### Problem
- User feedback: Yellow command highlighting didn't look good
- Complex arrow key handling caused issues

### Solution
- Removed custom input handling
- Restored simple `fgets()` for clean, standard input
- Arrow keys now work naturally (terminal handles them)

### Manual Testing Steps
```bash
# 1. Start client
bin/client 127.0.0.1 5000

# 2. Test command input
> CREATE test.txt
# Expected: Blue prompt "> ", white text input
# No yellow coloring on first word

# 3. Test arrow keys
# Type: CREATE test
# Press: Up Arrow
# Expected: Terminal's native history (or no visible escape sequences)
# Before fix: Would show ^[[A or similar escape codes

# 4. Test backspace
# Type: CREATEE test.txt
# Backspace to correct typo
# Expected: Works smoothly without color artifacts
```

---

## Quick Verification Checklist

Run this comprehensive test to verify all fixes:

```bash
#!/bin/bash
# Save as test_all_fixes.sh and run: bash test_all_fixes.sh

echo "=== Starting System ==="
pkill -f bin/nm; pkill -f bin/ss; sleep 1
bin/nm 5000 nm_data &
sleep 2
bin/ss 127.0.0.1 5000 6001 ss_data_1 &
bin/ss 127.0.0.1 5000 6002 ss_data_2 &
sleep 2

echo "=== Test 1: UNDO Fix ==="
# Manual: Run client and test UNDO as described above

echo "=== Test 2: Word Index Validation ==="
# Manual: Test negative and out-of-range indices

echo "=== Test 3: Timestamps ==="
# Manual: Check INFO before/after WRITE

echo "=== Test 4: EXEC Punctuation ==="
# Manual: EXEC file with echo "Test!"

echo "=== Test 5: Terminal Logging ==="
# Check if you see [INFO] messages in terminal where NM is running

echo "=== Test 6: Persistence ==="
# Restart NM and verify metadata survives

echo "=== Test 7: LIST vs USERS ==="
# Connect multiple clients, check LIST output

echo "All tests require manual client interaction. Refer to sections above."
```

---

## Files Modified

1. **src/ss/main.c**
   - Fixed UNDO to capture old state before modification
   - Added word index validation
   - Limited undo stack to single level

2. **src/nm/main.c**
   - Added `update_last_modified()` function
   - Updated WRITE and UNDO handlers to update timestamp
   - Fixed LIST command to show only active users

3. **src/nm/exec_utils.c**
   - Changed command splitting from punctuation-based to newline-based

4. **src/nm/nm_state.c**
   - Enhanced persistence format with full metadata
   - Added ACL and timestamp persistence
   - Backward compatible loading

5. **src/client/client_ui.c**
   - Removed yellow command highlighting
   - Restored simple fgets() input

6. **src/common/log.c**
   - Maintained dual output (file + terminal) via vlog_write()

---

## Verification After Restart

To verify persistence works correctly:

```bash
# Session 1: Setup
bin/nm 5000 nm_data &
bin/ss 127.0.0.1 5000 6001 ss_data_1 &
bin/client 127.0.0.1 5000

> CREATE persist.txt
> WRITE persist.txt 0
write> 1 Test persistence
write> ETIRW
> ADDACCESS -W persist.txt testuser
> INFO persist.txt
# Take note of all values

# Kill everything
pkill -f bin/nm
pkill -f bin/ss

# Session 2: Verify
bin/nm 5000 nm_data &
bin/ss 127.0.0.1 5000 6001 ss_data_1 &
bin/client 127.0.0.1 5000

> INFO persist.txt
# Compare with previous output - should match exactly
```

---

## Notes

- All fixes maintain backward compatibility
- Enhanced persistence format automatically handles old format files
- Terminal logging provides real-time visibility without breaking file logs
- Changes follow project specification precisely
- No breaking changes to existing functionality

## Testing Priority

**Critical (Must Test)**:
1. UNDO functionality
2. Word index validation
3. Persistence across restart

**Important (Should Test)**:
4. Last modified timestamps
5. EXEC command parsing
6. LIST command output

**Nice to Have (Can Test)**:
7. Terminal logging visibility
8. User interface (no yellow highlighting)
