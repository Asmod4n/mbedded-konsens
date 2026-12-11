# Review: doc/plan-repair-discard-and-limit.md

Repository /home/user/mbedded-konsens, branch repair-discard-and-limit.
Sources: PAR (FAST 2018) sections 3.4.2 and 3.4.3 (/tmp/claude-0/par/par.txt
lines 984-1070, and the model check at lines 1670-1680), Paxos, Omni-Paxos,
Raft. Nothing was built. No file in the repository was changed.

## Summary

The core rule of 3.3 is safe. A majority of the configuration without the
node that answers dont_have with a promise above the accepted round of the
node proves that no entry at or after `from_idx` was chosen in a round up
to that accepted round. Section A lists the cases I checked. Three faults
block the build. The discard ends in a fault proof because of the
high-water mark. The discard of a missing row ends the process. And the
one-entry rule turns a corrupted transfer into a dont_have vote.

## A. Safety cases checked for the rule in 3.3 (no fault found)

Let v be the entry of the node at index i, and r = the accepted round of
the node. Let D be the dont_have peers. If v was chosen in a round r0 <= r,
a majority M acked it in r0. M and D meet in a peer x. x cannot ack in r0
after its promise rose above r. So x acked v before its answer. At its
answer, x holds v. It holds v in its own round log, or in the log of a
later leader, which holds v by the Paxos invariant. So x answers have, not
dont_have. A value chosen in a round above r has no ack of the node, so
the discard removes no copy of it. Omni-Paxos acks a prefix length, so a
chosen index above i makes i chosen too. So "all entries after it" holds.

- In-flight accepts and an old leader that still counts acks. A peer in D
  refuses every round <= r. The node plus the peers outside D are fewer
  than a majority. So no value can be chosen at round <= r after the
  discard. The example in section 2 of the plan is correct.
- The node as the leader of r, with its own AcceptDecide still in flight.
  The peers that get it have promise r, so they do not count.
- A peer that syncs later. It takes v only in a round above r. That
  choice needs no copy of the node.
- Reconfiguration. A ballot starts with `config_id`
  (include/konsens/storage.hpp:22-29). The store of configuration c > 1
  has `decided_idx >= config_first_idx`
  (sequence_paxos.hpp:1291-1308, 2480-2487). So 3.3.2 already protects
  every entry before the StopSign. An undecided StopSign above `decided_idx`
  can go, like any other entry that was not chosen.
- Retired peers and peers that build do not answer.
  `handle` returns early for them (sequence_paxos.hpp:676-678, 703-719).
  They still count in the size of the configuration. That is correct.
- A peer in its own repair. Its answer stops at its own damage
  (sequence_paxos.hpp:2257-2264). That answer is have_faulty and does not
  count.
- Lose-after-stop and lose-after-crash. `stop()` syncs before the
  clean-stop mark (node.hpp:278-285). A start without the mark retires the
  node (node.hpp:70-95). Output of a step, the repair answer included, is
  held until its sync (node.hpp:1020-1050). So a promise in an answer is
  durable when the node reads it.
- verified_idx. Promises and acks stop at `verified_idx`
  (sequence_paxos.hpp:1327-1364). The repair answer reads the raw log
  (sequence_paxos.hpp:2255-2272). A peer that holds v answers have even
  when its promise would leave v out. This direction is safe.
- `handle_decide` (sequence_paxos.hpp:2102) sends `accepted` with
  `m->log_len`, without the bound of `verified_idx` or `synced_len`. This
  happens only when the decided index is above `log_len`
  (`update_decided`, :151-161). So `accepted_idx` is below the decided
  index of the leader, and `decide_if_chosen` returns at once (:2131).
  It chooses nothing, so the discard proof holds. It still breaks the
  statement of plan-execute-verify.md 2.7.4. That is outside this plan
  (see N1).
- `sync_by_the_caller`. Every change of round sets `synced_len_` to 0
  (:1345-1349). An AcceptSync in the same round lowers it to `sync_idx`
  (:2016). So a stale `synced_len_` cannot let the node count its own
  unsynced entries. S3 still asks for the explicit lowering.

## B. Findings

### B1. The discard falls below the high-water mark. Blocking.

Read: sequence_paxos.hpp:324-338 (`mark_of`, `is_below_mark`),
:1092-1101 (`scan_the_whole_log`), :1115 (`find_the_damaged_ranges`),
:1225-1230 (`vote_again`), :1414 (`read_checked_meta`), node.hpp:1280-1291.

`is_below_mark` is true when the pair (accepted_round, log_len) is lower
than the mark. The discard keeps the accepted round and lowers log_len.
So `vote_again` reads `inconsistent_storage` and stops voting.
`throw_on_a_damage` then calls `start_the_repair`.
`find_the_damaged_ranges` refuses the meta for the same reason. So the node
writes a fault proof and throws. `scan_the_whole_log` also compares with
`mark_.log_len`. node.hpp:2271 sorts client replies by `mark_.log_len`.

Proposed change. Add an item to 3.3. The function that commits the
discard sets `mark_.log_len = from_idx`, and keeps the promise, the
accepted round and the decided index. This is the one place where the
mark goes down. The plan states why the mark still guards: the mark
detects a store that loses a write, and the discard is a write of this
process. A test checks that the node votes, scans the whole log and
passes a clean stop and start after a discard.

### B2. The discard of a missing row ends the process. Blocking.

Read: src/persistent_storage.cpp:723-743 (`delete_entries`),
:1533-1563 (`append_on_prefix`); sequence_paxos.hpp:1121-1130 (a missing
row is a damaged range); doc/plan-repair.md section 6 ("A missing row is
repaired"); test/test_repair.cpp:382 (`delete_the_row`).

`delete_entries` requires `sqlite3_changes64 == to - from`, and returns
`missing_entry` otherwise. A damaged range can be a missing row. Then
`append_on_prefix(from_idx, {})` fails. In the transaction of
`write_the_passed_copies` a failed write throws `write_error`, so the
process ends.

Proposed change. Name the storage call that the discard uses. It deletes
the rows from `from_idx` to the end of the log and accepts rows that are
missing in a damaged range. Add a test: a missing row with a majority of
dont_have is discarded, and the node votes.

### B3. A corrupted transfer counts as dont_have. Blocking.

Read: plan 3.2.2 ("the range is one entry and the copy of that entry does
not pass"); program/frame.cpp:1-40 (a frame carries only a length, no
checksum); sequence_paxos.hpp:2188-2223 (`copy_fits_the_chain`).

Today a copy that does not pass changes nothing, so a corrupted transfer
only delays the repair. Under the plan a one-entry copy that does not pass
becomes a vote that the entry is not chosen. Let x be the only peer of
M ∩ D. One flipped bit in the answer of x, or a fault in the memory of x,
then discards a chosen entry. In PAR the follower decides dontHave on its
own data (par.txt 1040-1045). The leader does not decide it from a
payload that it cannot check.

Proposed change. `repair_entries` also carries the chain hash of the peer
before `from_idx` and the chain hash of its last entry. The node counts a
one-entry copy as dont_have only when all of these hold:
(a) the chain before `from_idx` equals the chain of the node;
(b) the copy gives the chain that the peer sent, so the transfer is
intact;
(c) that chain does not give the chain of the next own record.
In every other case the answer gives no decision. Add a test: a one-entry
answer with a changed byte and the chain of the peer is no decision.

### S1. With automatic_repairs = 0, the operator cannot allow a repair. Should fix.

Read: node.hpp:767-782 (`allow_one_more_repair`), :1297-1330; plan 3.1.4
and 3.1.5.

`allow_one_more_repair` writes 0, then `start_the_repair` reads 0. 0 >= 0
is true, so the node waits for the operator again. The call returns
success, and no repair runs. So 3.1.4 and 3.1.5 contradict each other.

Proposed change. `allow_one_more_repair` starts one repair past the
limit and counts it. One way is a parameter of `start_the_repair` that
says the operator allowed the repair. Add a test with 0.

### S2. The limit does not end a repair that waits. Should fix.

Read: plan title and 3.1; node.hpp:303-320 (`tick`);
sequence_paxos.hpp:2233-2243 (`ask_again_for_the_repair`).

The count bounds the starts of a repair. A repair that runs asks again at
each resend timeout, with no end, within one run of the process. That is
the case of the Jepsen run when no restart happens. The title says "a
limit ends a repair that waits". So the title claims a thing that does not
happen (rule "A name claims nothing that does not happen"). The owner
asked for a measurement that stops after too many attempts without
progress.

Proposed change. Choose one, and ask the owner:
(a) Count each round of `ask_again_for_the_repair` that brings no
decision. At a configurable limit the node goes to
`waits_for_the_operator`, which already stops the resends (node.hpp:309).
(b) Keep the count of starts, change the title, and say to the owner that
within one run the node waits, as PAR 3.4.2 says ("the system will remain
unavailable").

### S3. Lower verified_idx, synced_len and the execute-verify runs at the discard. Should fix.

Read: sequence_paxos.hpp:2016-2017 (what AcceptSync does on a truncation),
:1337-1343; doc/plan-repair.md item 7 ("`verified_idx_` does not fall
below its value before the pause") and its test "verified_idx is not
lower"; node.hpp:2387-2395 (`forget_the_runs`), :2019-2021, :2468.

After the discard, `verified_idx_` can be above `log_len`.
`handle_acceptdecide` extends from `verified_idx_` (:2063). New entries
between `from_idx` and the old `verified_idx_` would then count as checked
without a check. Today the state machine reaches AcceptDecide only after an
AcceptSync, which lowers it. The plan must not depend on that order.

Proposed change. The discard calls `lower_the_synced_len(from_idx)` and
sets `verified_idx_ = min(verified_idx_, from_idx)`. The node drops its
own results and tasks at indexes >= `from_idx`. Change plan-repair.md
item 7 to "a repair without a discard". The test "verified_idx is not
lower" covers only that case.

### S4. A range before the discarded range that has not passed. Should fix.

Read: plan 3.3.3; sequence_paxos.hpp:2312-2348.

3.3.3 says "Then the node scans again and votes again". Let the ranges be
[5,6) with no decision and [10,11) with a majority of dont_have. The node
discards from 10. It must stay in the repair for [5,6).

Proposed change. Say that the discard removes the range and every later
range from `repair_`. The node votes only when `repair_` is empty, as in
`write_the_passed_copies` today. Say that `chain_hash_before(from_idx)`
reads an intact record: two adjacent damaged records form one range
(:1121-1130). Add a test.

### S5. Gaps in the classification of 3.2. Should fix.

Read: plan 3.2.2; sequence_paxos.hpp:2225-2243, :2276-2310.

1. An answer with fewer entries than asked, and `log_len` equal to its
   end, is in no class. The log of the peer ends inside the range. State:
   no decision.
2. `ask_again_for_the_repair` clears `copies` at each resend. Say where the
   dont_have answers are kept, and that they stay across the resends. This
   is safe: the proof in A uses the facts at the time of the answer, and a
   promise only grows.
3. The rule "the first answer, whose `from_idx` is the start of the range"
   must also hold after a discard changes the ranges, and after a resend.
4. The proof in section 2 of the plan should state that dont_have means
   this: at its answer, the raw log of the peer does not hold the entry of
   the node at i, by length or by chain. It should also state that ack
   means an `accepted` message that the leader counted.

### S6. Tests that are missing. Should fix.

Add to test_repair.cpp:
1. After a discard: the node votes, `scan_the_whole_log` passes, and a
   clean stop and start work (B1).
2. A missing row is discarded (B2).
3. A corrupted one-entry answer is no decision (B3).
4. A range before the discarded one stays open, and the node stays silent
   (S4).
5. A peer in its own repair answers have_faulty with zero entries
   (`log_len > from_idx`).
6. An answer whose log ends inside a multi-entry range is no decision
   (S5.1).
7. The dont_have answers stay across a resend (S5.2).
8. A stale AcceptSync for the old log length is refused after the
   discard (the check `sync_idx > m->log_len` at :2005). A stale
   AcceptDecide is refused in the phase recover.
9. A discard of an undecided StopSign. The node then holds no pending
   configuration.
10. `verified_idx` and `synced_len` after a discard, with
    `sync_by_the_caller` (S3).
11. The new leader syncs the node after the discard. The logs of all nodes
    are then equal. Five nodes, as in the example of section 2 of the plan.
12. The existing test at test_repair.cpp:395 ("a copy with another entry
    at the index is refused"). Its peers hold promise == the accepted round
    of the node. State this in its comment, because under the plan the same
    answers with a higher promise discard.

Add to test_node.cpp: `automatic_repairs = 0` with `allow_one_more_repair`
(S1). Add a test that the count is written before the repair: a stop
during a remote repair, then the next start waits.

Add to test_wire.cpp: tag 35701 is no longer decoded.

### N1. `accepted` in `handle_decide` ignores the bound of verified_idx. Note.

Read: sequence_paxos.hpp:2087-2104. It chooses nothing (see A). It does
not follow plan-execute-verify.md 2.7.4. Use
`accepted_up_to_the_verified_idx`, or record why not. This is a separate
change.

### N2. "A crash interrupts a repair and counts" is not a case. Note.

Read: plan 3.1.3; doc/plan-repair.md item 8; node.hpp:70-95. A start
after a crash has no clean-stop mark and retires the node. Only a stop
matters. Change the wording of 3.1.3.

### N3. Counting at the start reverses the rule of 2026-11-09. Note for the owner.

Read: test_node.cpp:724-730; program/test/three_nodes.sh:292-298;
README.md:445-449. The owner approved this at 10:28. The plan should still
say one fact plainly. With the default 1, a node that stops in a repair,
for example in a stop of the whole cluster, waits for the operator at its
next start. Today it repairs by itself.

### N4. PAR has a simpler rule for a follower. Note.

PAR 3.4.3 (par.txt 1031-1034): the leader holds all committed data, so
the faulty entries of a follower that the leader does not know about are
uncommitted. In Omni-Paxos, the leader of a round above r, in its phase
accept, holds every entry chosen in a round <= r. One answer from that
leader that lacks the entry is then enough. The majority rule of the plan
is also safe. It works when no leader exists. It needs more answers. No
change is required. This can go to the owner as an option.

### N5. A stale leader can record a step back. Note.

Read: sequence_paxos.hpp:1587-1606. Assume that the leader of r still
believes that it leads, and the node joins it again after the discard.
The leader then records a `peer_step_back` for the lower `accepted_idx`.
That leader has lost its majority, and the record only stays in a list.
This is harmless. The plan can say it.

### N6. A rolling upgrade. Note.

The new tag 35704 replaces 35701. A node of the old version cannot read
the new answer, and the new version cannot read the old one. A node in
repair during a mixed version gets no usable answer. Say this in the
plan, or in the notes of the release.

## Verdict

Not approved. B1, B2 and B3 block. After the plan takes the changes for
B1-B3 and S1-S5, it can be approved without a further full review. The
rule of 3.3 itself is sound.
