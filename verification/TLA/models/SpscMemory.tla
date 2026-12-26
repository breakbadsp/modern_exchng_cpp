------------------------------ MODULE SpscMemory ------------------------------
EXTENDS Naturals, Sequences

CONSTANTS Capacity, MaxItem, RelaxedTailRead
VARIABLES head, tail, cachedHead, cachedTail, visibleThrough, slots, writing, batch

State == <<head, tail, cachedHead, cachedTail, visibleThrough, slots, writing, batch>>
Slot(n) == n % Capacity
Init ==
    /\ head = 0 /\ tail = 0 /\ cachedHead = 0 /\ cachedTail = 0
    /\ visibleThrough = 0
    /\ slots = [n \in 0..(Capacity - 1) |-> 0]
    /\ writing = FALSE /\ batch = <<>>

\* A stale acquire of head can retain an older cache value.
RefreshHead ==
    /\ ~writing /\ tail - cachedHead = Capacity
    /\ cachedHead' \in cachedHead..head
    /\ UNCHANGED <<head, tail, cachedTail, visibleThrough, slots, writing, batch>>

Write ==
    /\ ~writing /\ tail < MaxItem /\ tail - cachedHead < Capacity
    /\ slots' = [slots EXCEPT ![Slot(tail)] = tail + 1]
    /\ writing' = TRUE
    /\ UNCHANGED <<head, tail, cachedHead, cachedTail, visibleThrough, batch>>

PublishTail ==
    /\ writing
    /\ tail' = tail + 1
    /\ writing' = FALSE
    /\ UNCHANGED <<head, cachedHead, cachedTail, visibleThrough, slots, batch>>

\* An acquire that observes a release of tail also observes the preceding writes.
RefreshTail ==
    /\ Len(batch) = 0 /\ head = cachedTail
    /\ cachedTail' \in cachedTail..tail
    /\ visibleThrough' = IF RelaxedTailRead THEN visibleThrough ELSE cachedTail'
    /\ UNCHANGED <<head, tail, cachedHead, slots, writing, batch>>

\* ConsumeBatch reads one or more items in order before releasing head_.
Read ==
    /\ head + Len(batch) < cachedTail
    /\ LET pos == head + Len(batch)
           val == IF pos < visibleThrough THEN slots[Slot(pos)] ELSE 0
       IN batch' = Append(batch, val)
    /\ UNCHANGED <<head, tail, cachedHead, cachedTail, visibleThrough, slots, writing>>

PublishHead ==
    /\ Len(batch) > 0
    /\ head' = head + Len(batch)
    /\ batch' = <<>>
    /\ UNCHANGED <<tail, cachedHead, cachedTail, visibleThrough, slots, writing>>

Next == RefreshHead \/ Write \/ PublishTail \/ RefreshTail \/ Read \/ PublishHead \/ UNCHANGED State

ValidPrefix ==
    /\ cachedHead <= head /\ head <= cachedTail /\ cachedTail <= tail
    /\ head + Len(batch) <= cachedTail
    /\ tail - head <= Capacity
    /\ writing => tail - head < Capacity

ReadPublishedItem == \A i \in 1..Len(batch) : batch[i] = head + i
ReadingSlotOwned == \A i \in 1..Len(batch) : slots[Slot(head + i - 1)] = batch[i]
===============================================================================
