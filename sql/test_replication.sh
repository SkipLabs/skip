#!/bin/bash

set -e

# Run all four replication suites in a single GNU parallel pool:
# - test_replication_no_constraints.sh: multiset CRDT where concurrent inserts
#   win over deletes (vector clock detects concurrency and honours 'you cannot
#   modify what you haven't seen')
# - test_replication_primary_key.sh: last-writer-wins defined by vector clock
#   partial ordering with row-data tiebreaking
# - test_cyclic_replication.sh: do not reflect updates causing replication cycles
# - test_no_acl_replication.sh: replication when no ACLs are defined
{
    for script in \
        ./test_replication_no_constraints.sh \
        ./test_replication_primary_key.sh \
        ./test_cyclic_replication.sh \
        ./test_no_acl_replication.sh
    do
        "$script" --list | while IFS= read -r test_name; do
            printf '%s\t%s\n' "$script" "$test_name"
        done
    done
} | parallel --colsep '\t' '{1} {2}'
