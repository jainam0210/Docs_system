#!/bin/bash
# Test script for multiple Storage Servers

echo "========================================="
echo "Testing Multiple Storage Servers"
echo "========================================="
echo ""

# Colors for output
GREEN='\033[0;32m'
BLUE='\033[0;34m'
RED='\033[0;31m'
NC='\033[0m' # No Color

# Cleanup function
cleanup() {
    echo ""
    echo "Cleaning up..."
    pkill -f "bin/nm" 2>/dev/null
    pkill -f "bin/ss" 2>/dev/null
    pkill -f "bin/client" 2>/dev/null
    rm -f nm.log ss*.log client.log
}

# Set trap to cleanup on exit
trap cleanup EXIT

# Clean old data
echo -e "${BLUE}[1/7] Cleaning old data...${NC}"
rm -rf nm_data ss_data_1 ss_data_2 ss_data_3
mkdir -p nm_data ss_data_1/files ss_data_1/prev ss_data_2/files ss_data_2/prev ss_data_3/files ss_data_3/prev
echo "" > nm_data/index.tsv

# Start Name Server
echo -e "${BLUE}[2/7] Starting Name Server on port 5000...${NC}"
bin/nm 5000 nm_data > /dev/null 2>&1 &
NM_PID=$!
sleep 1

# Verify NM started
if ! ps -p $NM_PID > /dev/null; then
    echo -e "${RED}✗ Failed to start Name Server${NC}"
    exit 1
fi
echo -e "${GREEN}✓ Name Server started (PID: $NM_PID)${NC}"

# Start Storage Server 1
echo -e "${BLUE}[3/7] Starting Storage Server 1 on port 6000...${NC}"
bin/ss 127.0.0.1 5000 6000 ss_data_1 > /dev/null 2>&1 &
SS1_PID=$!
sleep 1
if ! ps -p $SS1_PID > /dev/null; then
    echo -e "${RED}✗ Failed to start SS1${NC}"
    exit 1
fi
echo -e "${GREEN}✓ Storage Server 1 started (PID: $SS1_PID)${NC}"

# Start Storage Server 2
echo -e "${BLUE}[4/7] Starting Storage Server 2 on port 6001...${NC}"
bin/ss 127.0.0.1 5000 6001 ss_data_2 > /dev/null 2>&1 &
SS2_PID=$!
sleep 1
if ! ps -p $SS2_PID > /dev/null; then
    echo -e "${RED}✗ Failed to start SS2${NC}"
    exit 1
fi
echo -e "${GREEN}✓ Storage Server 2 started (PID: $SS2_PID)${NC}"

# Start Storage Server 3
echo -e "${BLUE}[5/7] Starting Storage Server 3 on port 6002...${NC}"
bin/ss 127.0.0.1 5000 6002 ss_data_3 > /dev/null 2>&1 &
SS3_PID=$!
sleep 1
if ! ps -p $SS3_PID > /dev/null; then
    echo -e "${RED}✗ Failed to start SS3${NC}"
    exit 1
fi
echo -e "${GREEN}✓ Storage Server 3 started (PID: $SS3_PID)${NC}"

echo ""
echo -e "${BLUE}[6/7] Creating test files...${NC}"

# Create test files to verify load balancing
for i in {1..9}; do
    echo "Creating file${i}.txt..."
    (
        sleep 0.5
        echo "testuser"
        sleep 0.2
        echo "CREATE file${i}.txt"
        sleep 0.2
        echo "QUIT"
    ) | bin/client 127.0.0.1 5000 > /dev/null 2>&1
    sleep 0.3
done

echo -e "${GREEN}✓ Created 9 test files${NC}"
echo ""

# Check distribution
echo -e "${BLUE}[7/7] Checking file distribution...${NC}"
echo ""

SS1_COUNT=$(ls -1 ss_data_1/files/ 2>/dev/null | wc -l)
SS2_COUNT=$(ls -1 ss_data_2/files/ 2>/dev/null | wc -l)
SS3_COUNT=$(ls -1 ss_data_3/files/ 2>/dev/null | wc -l)

echo "┌──────────────────────────────────────┐"
echo "│     FILE DISTRIBUTION RESULTS        │"
echo "├──────────────────────────────────────┤"
echo "│ Storage Server 1 (port 6000): $SS1_COUNT files │"
echo "│ Storage Server 2 (port 6001): $SS2_COUNT files │"
echo "│ Storage Server 3 (port 6002): $SS3_COUNT files │"
echo "├──────────────────────────────────────┤"
echo "│ Total: $((SS1_COUNT + SS2_COUNT + SS3_COUNT)) files                         │"
echo "└──────────────────────────────────────┘"
echo ""

# List files on each SS
echo "Files on each Storage Server:"
echo ""

echo -e "${BLUE}SS1 (port 6000):${NC}"
ls -1 ss_data_1/files/ 2>/dev/null | sed 's/^/  - /' || echo "  (empty)"
echo ""

echo -e "${BLUE}SS2 (port 6001):${NC}"
ls -1 ss_data_2/files/ 2>/dev/null | sed 's/^/  - /' || echo "  (empty)"
echo ""

echo -e "${BLUE}SS3 (port 6002):${NC}"
ls -1 ss_data_3/files/ 2>/dev/null | sed 's/^/  - /' || echo "  (empty)"
echo ""

# Check NM metadata
echo "NM Metadata (nm_data/index.tsv):"
echo "────────────────────────────────────"
cat nm_data/index.tsv | column -t -s$'\t'
echo ""

# Verify all files are accessible
echo -e "${BLUE}Testing file accessibility...${NC}"
ALL_OK=true
for i in {1..9}; do
    OUTPUT=$(
        (
            echo "testuser"
            sleep 0.1
            echo "READ file${i}.txt"
            sleep 0.1
            echo "QUIT"
        ) | bin/client 127.0.0.1 5000 2>&1 | grep -v "Reconnected" | tail -3
    )
    
    if echo "$OUTPUT" | grep -q "ERR"; then
        echo -e "${RED}✗ file${i}.txt NOT accessible${NC}"
        ALL_OK=false
    else
        echo -e "${GREEN}✓ file${i}.txt accessible${NC}"
    fi
done

echo ""
if [ "$ALL_OK" = true ]; then
    echo -e "${GREEN}✓ All files are accessible through NM${NC}"
else
    echo -e "${RED}✗ Some files are not accessible${NC}"
fi

echo ""
echo "========================================="
echo "Test Complete!"
echo "========================================="
echo ""
echo "To manually test:"
echo "  bin/client 127.0.0.1 5000"
echo ""
echo "Servers are still running. Press Ctrl+C to stop."
echo ""

# Keep servers running
wait
