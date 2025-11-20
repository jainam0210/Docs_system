#!/bin/bash

cd /root/osn/cp_1/course-project-gojonotgujju

# Start both clients at the EXACT SAME TIME (no delay)
{
    echo "alice"
    sleep 0.3
    echo "WRITE conctest.txt 0"
    sleep 2
    echo "1 Alice-simul"
    echo "ETIRW"
    echo "QUIT"
} | bin/client 127.0.0.1 5000 > alice_simul.log 2>&1 &

{
    echo "bob"
    sleep 0.3
    echo "WRITE conctest.txt 0"
    sleep 2
    echo "1 Bob-simul"
    echo "ETIRW"
    echo "QUIT"
} | bin/client 127.0.0.1 5000 > bob_simul.log 2>&1 &

wait

echo "=== ALICE (SIMULTANEOUS) ==="
cat alice_simul.log | tail -10
echo ""
echo "=== BOB (SIMULTANEOUS) ==="
cat bob_simul.log | tail -10
echo ""
echo "=== FINAL CONTENT ==="
echo -e "setup\nREAD conctest.txt\nQUIT" | bin/client 127.0.0.1 5000 | grep -v "^>" | grep -v "^Enter" | grep -v "Available" | grep -v "Enhanced" | grep -v "Goodbye" | grep -v "logged in" | grep -v "commands:" | tail -2
