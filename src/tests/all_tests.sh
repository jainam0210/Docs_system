#!/bin/bash
# =============================================================================
# Integration test suite for the Distributed Document System (Docs++)
#
# Talks directly to a running Name Server over the wire protocol described in
# src/common/protocol.h, using bash's built-in /dev/tcp (no netcat needed).
#
# Usage:
#   ./bin/nm 5000 nm_data &
#   ./bin/ss 127.0.0.1 5000 6000 ss_data &
#   sleep 1
#   bash tests/all_tests.sh [nm_host] [nm_port]
#
# Must be run with bash, not sh (uses bash-only /dev/tcp and {fd} syntax).
# =============================================================================

set -u

NM_HOST="${1:-127.0.0.1}"
NM_PORT="${2:-5000}"
TIMEOUT=2

PASS=0
FAIL=0
TOTAL=0

GREEN='\033[0;32m'
RED='\033[0;31m'
CYAN='\033[0;36m'
NC='\033[0m'

# read_block sets these two globals directly -- it must NOT be called via
# command substitution $(...), since that runs in a subshell and any
# variables it sets would be lost when the subshell exits.
LAST_STATUS=""
LAST_BODY=""

# ---------------------------------------------------------------------------
# Low-level protocol helpers
# ---------------------------------------------------------------------------

# open_conn VARNAME  -- opens a TCP connection to the NM, stores the fd number in VARNAME
open_conn() {
    local __var=$1
    exec {NEWFD}<>"/dev/tcp/${NM_HOST}/${NM_PORT}"
    printf -v "$__var" '%s' "$NEWFD"
}

close_conn() {
    local fd=$1
    exec {fd}<&- 2>/dev/null
    exec {fd}>&- 2>/dev/null
}

send_line() {
    local fd=$1 line=$2
    printf '%s\n' "$line" >&"$fd"
}

# read_block FD  -- reads one server response and sets LAST_STATUS ("OK"/"ERR")
# and LAST_BODY (response body for OK, raw ERR line for errors).
read_block() {
    local fd=$1
    local first_line
    IFS= read -r -t "$TIMEOUT" -u "$fd" first_line
    if [[ "$first_line" == ERR* ]]; then
        LAST_STATUS="ERR"
        LAST_BODY="$first_line"
        return 0
    fi
    if [[ "$first_line" != OK* ]]; then
        LAST_STATUS="ERR"
        LAST_BODY="UNEXPECTED: $first_line"
        return 0
    fi
    LAST_STATUS="OK"
    local body="" line
    while IFS= read -r -t "$TIMEOUT" -u "$fd" line; do
        if [[ "$line" == "." ]]; then break; fi
        body+="${line}"$'\n'
    done
    LAST_BODY="$body"
}

# register FD USERNAME
register() {
    send_line "$1" "REGISTER $2"
    read_block "$1"
}

# ---------------------------------------------------------------------------
# Test bookkeeping
# ---------------------------------------------------------------------------

run_test() {
    local id=$1 name=$2 result=$3
    TOTAL=$((TOTAL + 1))
    if [[ "$result" -eq 0 ]]; then
        echo -e "  ${GREEN}PASS${NC} [$id] $name"
        PASS=$((PASS + 1))
    else
        echo -e "  ${RED}FAIL${NC} [$id] $name  (status=$LAST_STATUS body=[$LAST_BODY])"
        FAIL=$((FAIL + 1))
    fi
}

print_header() {
    echo ""
    echo -e "${CYAN}== $1 ==${NC}"
}

# ---------------------------------------------------------------------------
# Setup: unique filenames per run so re-running the suite doesn't collide
# with a previous run's leftover state in nm_data/ss_data.
# ---------------------------------------------------------------------------
RUN_ID=$$
FILE_A="test_${RUN_ID}_a.txt"
FILE_B="test_${RUN_ID}_b.txt"
USER_OWNER="owner_${RUN_ID}"
USER_OTHER="other_${RUN_ID}"
USER_GHOST="ghost_${RUN_ID}"   # deliberately never registered

echo "Connecting to NM at ${NM_HOST}:${NM_PORT} ..."

# =============================================================================
print_header "1. Authentication guard"
# =============================================================================

open_conn CONN_UNREG
send_line "$CONN_UNREG" "CREATE ${FILE_A}"
read_block "$CONN_UNREG"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"Register first"* ]]
run_test "1.1" "Command before REGISTER is rejected" $?
close_conn "$CONN_UNREG"

# =============================================================================
print_header "2. CREATE"
# =============================================================================

open_conn CONN_OWNER
register "$CONN_OWNER" "$USER_OWNER"

send_line "$CONN_OWNER" "CREATE ${FILE_A}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" ]]
run_test "2.1" "CREATE succeeds for a new file" $?

send_line "$CONN_OWNER" "CREATE ${FILE_A}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"File exists"* ]]
run_test "2.2" "Duplicate CREATE is rejected with File exists" $?

send_line "$CONN_OWNER" "CREATE"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"Missing filename"* ]]
run_test "2.3" "CREATE with no filename is a bad request" $?

# =============================================================================
print_header "3. READ"
# =============================================================================

send_line "$CONN_OWNER" "READ ${FILE_A}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" ]]
run_test "3.1" "READ on an empty freshly-created file succeeds" $?

send_line "$CONN_OWNER" "READ nonexistent_${RUN_ID}.txt"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"No such file"* ]]
run_test "3.2" "READ on a nonexistent file returns Not Found" $?

# =============================================================================
print_header "4. WRITE + read-back"
# =============================================================================

send_line "$CONN_OWNER" "WRITE ${FILE_A} 0"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" ]]
run_test "4.1" "WRITE opens a session on sentence 0" $?

send_line "$CONN_OWNER" "1 Hello from the test suite."
send_line "$CONN_OWNER" "ETIRW"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" ]]
run_test "4.2" "WRITE session commits successfully" $?

send_line "$CONN_OWNER" "READ ${FILE_A}"
read_block "$CONN_OWNER"
[[ "$LAST_BODY" == *"Hello from the test suite."* ]]
run_test "4.3" "Content written is visible on next READ" $?

# =============================================================================
print_header "5. INFO"
# =============================================================================

send_line "$CONN_OWNER" "INFO ${FILE_A}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" && "$LAST_BODY" == *"Owner: ${USER_OWNER}"* ]]
run_test "5.1" "INFO reports the correct owner" $?

send_line "$CONN_OWNER" "INFO nonexistent_${RUN_ID}.txt"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "ERR" ]]
run_test "5.2" "INFO on a missing file returns an error" $?

# =============================================================================
print_header "6. VIEW"
# =============================================================================

send_line "$CONN_OWNER" "VIEW"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" && "$LAST_BODY" == *"${FILE_A}"* ]]
run_test "6.1" "VIEW lists a file the user has access to" $?

send_line "$CONN_OWNER" "VIEW -l"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" && "$LAST_BODY" == *"Filename"* ]]
run_test "6.2" "VIEW -l shows the detailed table header" $?

# =============================================================================
print_header "7. Access control (second user)"
# =============================================================================

open_conn CONN_OTHER
register "$CONN_OTHER" "$USER_OTHER"

send_line "$CONN_OTHER" "READ ${FILE_A}"
read_block "$CONN_OTHER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"No access"* ]]
run_test "7.1" "A user with no ACL entry is forbidden from READ" $?

send_line "$CONN_OTHER" "DELETE ${FILE_A}"
read_block "$CONN_OTHER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"Owner only"* ]]
run_test "7.2" "A non-owner cannot DELETE the file" $?

send_line "$CONN_OWNER" "ADDACCESS -W ${FILE_A} ${USER_GHOST}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"does not exist"* ]]
run_test "7.3" "ADDACCESS rejects a never-registered username" $?

send_line "$CONN_OWNER" "ADDACCESS -W ${FILE_A} ${USER_OTHER}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" ]]
run_test "7.4" "Owner grants write access to another user" $?

send_line "$CONN_OWNER" "ADDACCESS -W ${FILE_A} ${USER_OTHER}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"already has this access"* ]]
run_test "7.5" "Re-granting the same access level is a conflict" $?

send_line "$CONN_OTHER" "READ ${FILE_A}"
read_block "$CONN_OTHER"
[[ "$LAST_STATUS" == "OK" && "$LAST_BODY" == *"Hello from the test suite."* ]]
run_test "7.6" "After grant, the other user can READ the file" $?

send_line "$CONN_OWNER" "REMACCESS ${FILE_A} ${USER_OWNER}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"cannot remove their own access"* ]]
run_test "7.7" "Owner cannot revoke their own access" $?

send_line "$CONN_OWNER" "REMACCESS ${FILE_A} ${USER_OTHER}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" ]]
run_test "7.8" "Owner revokes another user's access" $?

send_line "$CONN_OTHER" "READ ${FILE_A}"
read_block "$CONN_OTHER"
[[ "$LAST_STATUS" == "ERR" ]]
run_test "7.9" "After revoke, the other user loses READ access" $?

# =============================================================================
print_header "8. STREAM"
# =============================================================================

send_line "$CONN_OWNER" "STREAM ${FILE_A}"
read_block "$CONN_OWNER"
[[ "$LAST_STATUS" == "OK" && "$LAST_BODY" == *"Hello"* ]]
run_test "8.1" "STREAM returns the file content word-by-word" $?

# =============================================================================
print_header "9. DELETE"
# =============================================================================

open_conn CONN_B
register "$CONN_B" "$USER_OWNER"
send_line "$CONN_B" "CREATE ${FILE_B}"
read_block "$CONN_B"

send_line "$CONN_B" "DELETE ${FILE_B}"
read_block "$CONN_B"
[[ "$LAST_STATUS" == "OK" ]]
run_test "9.1" "Owner can DELETE their own file" $?

send_line "$CONN_B" "READ ${FILE_B}"
read_block "$CONN_B"
[[ "$LAST_STATUS" == "ERR" && "$LAST_BODY" == *"No such file"* ]]
run_test "9.2" "Deleted file no longer exists" $?

close_conn "$CONN_OWNER"
close_conn "$CONN_OTHER"
close_conn "$CONN_B"

# =============================================================================
echo ""
echo -e "${CYAN}== Summary ==${NC}"
echo "Total:  $TOTAL"
echo -e "${GREEN}Passed: $PASS${NC}"
if [[ "$FAIL" -gt 0 ]]; then
    echo -e "${RED}Failed: $FAIL${NC}"
    exit 1
else
    echo "Failed: 0"
    exit 0
fi