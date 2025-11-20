#!/bin/bash
cd /root/osn/cp_1/course-project-gojonotgujju

# Alice starts writing (holds lock for 3 seconds)
{
    echo "alice"
    sleep 0.5
    echo "WRITE lockfile.txt 0"
    sleep 3
    echo "1 Alice-wins"
    echo "ETIRW"
    echo "QUIT"
} | bin/client 127.0.0.1 5000 > alice_test.log 2>&1 &

# Bob tries after 1.5 seconds (should be blocked by NM)
sleep 1.5
{
    echo "bob"
    echo "WRITE lockfile.txt 0"
    echo "1 Bob-blocked"
    echo "ETIRW"
    echo "QUIT"
} | bin/client 127.0.0.1 5000 > bob_test.log 2>&1 &

wait

echo "=== ALICE LOG ==="
tail -8 alice_test.log
echo ""
echo "=== BOB LOG ==="
tail -8 bob_test.log
echo ""
echo "=== FINAL CONTENT (should only have Alice's edit) ==="
echo -e "owner\nREAD lockfile.txt\nQUIT" | bin/client 127.0.0.1 5000 2>&1 | grep -v ">" | grep -v "Enter" | grep -v "commands" | grep -v "Enhanced" | grep -v "Goodbye" | grep -v "logged" | tail -2
echo ""
echo "=== NM LOCK LOGS ==="
grep "NM LOCK" nm_new.log | tail -5
