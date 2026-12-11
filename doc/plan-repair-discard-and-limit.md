# Plan: a repair discards an uncommitted entry, and a limit counts the starts of a repair

Branch repair-discard-and-limit, from main 920bd46. Owner 2026-12-11
10:28: each attempt of a repair counts, the limit is configurable, and at
the limit the node gives up. Owner 10:32 ("Okay"): the discard rule of
PAR and the limit, as a plan with a review. Review:
doc/review-plan-repair-discard-and-limit.md; its findings B1 to B3 and
S1 to S6 are folded in below.

Marks: "provisional" marks a form or a name that waits on the owner.

## 1. Facts checked in this session

1. Jepsen, rw-register, main 654c088, 2026-11-11: n4 and n5 retired by
   01:33:32. n3 started 17 times, and each start ran a repair that never
   ended (jepsen-nightly f05a000, n3-konsensd.log). konsensd logs
   neither the damaged range nor the answers of the peers, so the
   damaged index of n3 is not known.
2. node.db counts repairs. `start_the_repair` reads the count
   (include/konsens/node.hpp:1303) and waits for the operator when it is
   at `automatic_repairs` (node.hpp:151, value 1). The count grows only
   in `vote_again_after_the_repair` (node.hpp:1352), so only at the end
   of a repair. A repair that never ends never counts. README:445-449
   states this for a stop: "the stopped repair does not count" (owner
   2026-11-09).
3. A copy passes only when its chain gives the chain of the next own
   record (`copy_fits_the_chain`, sequence_paxos.hpp:2180-2223). A peer
   answers the entries it holds up to its log length, and stops before
   its own damage (`handle_repair_request`, :2246-2274). The node drops
   an answer whose count differs from the request (:2284-2286). When no
   copy passes, the node asks again at each resend timeout and never
   ends (doc/plan-repair.md 4.9, test_repair.cpp:395 and :437).
   doc/plan-repair.md section 7 left out "a discard of an uncommitted
   entry".
4. `append_on_prefix(from_idx, {})` deletes the rows from `from_idx` to
   the end of the log and writes `log_len` and `last_chain_hash` of the
   shorter log into the meta record (src/persistent_storage.cpp:1533).
5. The wire tags 35700 to 35703 are taken (include/konsens/message.hpp).
   `repair_entries` has the tag 35701.

## 2. Consensus

PAR, "Protocol-Aware Recovery for Consensus-Based Storage" (Alagappan
et al., FAST 2018), sections 3.2, 3.4.2 and 3.4.3:

1. A node with a faulty entry asks the other nodes. Each answers have,
   dontHave, or have but faulty.
2. A correct copy repairs the entry.
3. When a majority of the cluster, without the faulty node, answers
   dontHave, the entry is not committed. The node discards it and all
   entries after it, because entries are committed in order.
4. Otherwise the node waits. When every copy of a committed entry is
   faulty, the system stays unavailable. That is correct.
5. In PAR the nodes that answer dontHave are in a newer term than the
   faulty entry, because the faulty node asks as leader of that term.

The count of attempts with a limit is the form of systemd
(`StartLimitBurst`, `StartLimitIntervalSec`): each start counts, the
limit is configurable, and at the limit the unit stays failed until an
operator acts. PAR and Paxos Made Live keep a node with a faulty store
out of the votes until it is repaired. No source discards a possibly
committed entry to end a wait.

Evaluation for us. Rule 3 needs a condition that PAR gets from its
terms. Our node in a repair is silent and is no leader. A peer whose
promise equals the accepted round of the node can still accept an
entry of that round from its leader after its answer. Example with five
nodes: the leader n4 of round r appends v at index i; n3 accepts v and
is then damaged; n1, n2 and n5 answer dontHave; then n1 accepts v from
n4, and n4 counts n3, n4 and n1, so v is chosen with two copies left.
So a dontHave counts only from a peer whose promise is greater than the
accepted round of the node. Such a peer accepts nothing of that round
again. Proof sketch: v chosen in round r needs a majority M that
accepted v in r. The dontHave peers D are a majority without the node,
so some x is in M and in D. x accepted v in r. Its promise is now above
r, so it either still holds v, or it took the log of a leader of a later
round, and that log holds v by the invariant of Paxos. Either way x
answers have, not dontHave.

## 3. The form

### 3.1 The limit (owner 10:28)

1. `node_config` gets `std::uint64_t automatic_repairs` with the
   default `default_automatic_repairs` = 1, the value of the constant
   `automatic_repairs` that the field replaces. konsensd reads the key
   `automatic_repairs` from its table `[node]`; a missing key takes the
   default.
2. `start_the_repair` writes `count + 1` into node.db before the local
   repair, when the count is below the limit. At the limit the node
   waits for the operator, as today. `vote_again_after_the_repair`
   writes no count. So a repair that a stop interrupts counts. This
   replaces "the stopped repair does not count" (owner 2026-11-09). A
   crash in a repair retires the node, as today.
3. `allow_one_more_repair` writes 0 and starts one repair past the limit,
   and that repair counts 1. So `automatic_repairs = 0` makes every
   repair wait for the operator, and the operator can still allow one.
4. Within one start the node asks again at each resend timeout and
   waits, as PAR says (section 2, item 4). The limit counts starts, not
   rounds of asking. Owner question: count the rounds too.

### 3.2 The answer of a peer

1. `repair_entries` gets four members at the end, all read in the read
   transaction of the answer: `ballot promise` and `std::uint64_t
   log_len` from the meta record of the peer, `chain_hash chain_before`
   (the chain of the peer before `from_idx`) and `chain_hash
   chain_after` (the chain of the peer after the last entry of the
   answer). The changed struct gets the new tag 35704; 35701 is no
   longer used (owner 2026-12-08: a struct that changes gets a new tag).
   Provisional: the tag.
2. The node classifies the first answer of a peer for a range, the one
   whose `from_idx` is the start of the range. The enum is
   `repair_answer`: have, dont_have, have_faulty (PAR) and different
   (doc/plan-repair.md 4.9). Provisional: the names.
   - have: the whole copy passes `copy_fits_the_chain`. As today.
   - dont_have: the answer holds no entry and `log_len <= from_idx`; or
     the range is one entry, `chain_before` equals the own chain before
     `from_idx`, the copy gives `chain_after`, and `chain_after` does not
     give the chain of the next own record (review B3).
   - have_faulty: the answer holds fewer entries than asked and
     `log_len` is greater than the end of the answer.
   - different: every other answer. It is no decision.
3. The answers stay for the whole start of the repair. A resend asks
   again but keeps them.
4. A dont_have answer with no entry depends on an intact transfer, as
   every other message of the protocol does. TLS (owner 2026-10-17)
   covers it.

### 3.3 The discard (PAR, rule 3)

1. A range is discarded when the count of distinct peers that answer
   dont_have with `promise > accepted_round` of the node reaches the
   majority of the configuration. The node does not count itself.
2. A range is never discarded when `from_idx < decided_idx` of the node,
   and only when every range before it has passed (review S4).
3. One write transaction writes the passed copies before the range and
   then calls the new storage member `truncate_entries(from_idx)`
   (provisional; Raft calls this a truncation). It deletes every row
   from `from_idx`, also where a row is missing (review B2), and writes
   `log_len = from_idx` and the chain before `from_idx` into the meta
   record. Every storage of the tests implements it.
4. After the commit the node sets its high-water mark to the mark of the
   new meta record (review B1), lowers `verified_idx_` and the synced
   length to at most `from_idx`, and the node drops its own results at
   and after the new log length (review S3). Then it scans again and
   votes again, as after a repair today. A leader then syncs its log as
   for any follower that lags.

### 3.4 What the operator sees

1. `sequence_paxos` gets `get_repair()`, which returns the damaged
   ranges with the answer of each peer.
2. konsensd logs the count at each start of a repair (`repair 1 of 1`),
   each range, each change of the answer of a peer, and a discard.

## 4. Tests

Each test uses the public API.

test_repair.cpp:
1. A majority of dont_have answers with a higher promise discards the
   range and all after it. The node votes, scans its log, stops cleanly
   and starts again. A leader then syncs it, and all logs are equal.
2. The same answers with a promise equal to the accepted round of the
   node do not discard. The test at test_repair.cpp:395 states this.
3. A range below the own decided index is never discarded.
4. A missing row is discarded.
5. A one-entry copy with a changed byte and the chain of the peer is no
   decision.
6. A peer in its own repair answers have_faulty and does not count.
7. An answer whose log ends inside a range of two entries is no
   decision.
8. The answers stay across a resend.
9. A range before the discarded one that has not passed keeps the node
   silent.
10. A minority of dont_have answers does not discard (five nodes, two
    answer: the case of the Jepsen run).

test_node.cpp:
11. A stop during a repair counts. With the limit 1, the next start
    waits for the operator. The test at test_node.cpp:731 takes
    `automatic_repairs = 2`.
12. With the limit 3, three repairs run by themselves and the fourth
    waits. With 0 the first waits, and `allow_one_more_repair` starts
    it.

test_wire.cpp: `repair_entries` with its new members. program/test: the
key `automatic_repairs`; three_nodes.sh:298 takes the new count.

## 5. Not in this plan

- No discard of a range of more than one entry by a copy that differs.
- No repair of the rows of `data` and `session`.
- No time window for the count, as `StartLimitIntervalSec` has.
- Jepsen stays paused (owner 2026-12-11).

## 6. Data of this plan

- Build directories under the scratchpad: made again by the build
  command.
- Clones of the dependencies under the scratchpad: made again by git.
- Podman image localhost/konsens-build: made again from its Containerfile.
