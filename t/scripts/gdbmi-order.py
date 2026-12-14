# Read "IDSET: STATE" lines of combined results from stdin, and print the
# sequence of states of each rank, e.g. "0: stopped running stopped".
import sys

from flux.idset import IDset

states = {}
for line in sys.stdin:
    ranks, _, state = line.strip().partition(": ")
    for rank in IDset(ranks):
        states.setdefault(rank, []).append(state)
for rank in sorted(states):
    print(f"{rank}: {' '.join(states[rank])}")
