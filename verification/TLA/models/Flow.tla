--------------------------------- MODULE Flow ---------------------------------
EXTENDS Naturals, Sequences

CONSTANTS Capacity, MaxCommand, EarlyStop
VARIABLES inbound, outbound, finished, issued, busy, phase, batch, held, gateway

State == <<inbound, outbound, finished, issued, busy, phase, batch, held, gateway>>
InboundUsed == held + Len(batch) + Len(inbound)
Init ==
    /\ inbound = <<>> /\ outbound = <<>> /\ finished = <<>>
    /\ issued = 0 /\ busy = <<>>
    /\ phase = "run" /\ batch = <<>> /\ held = 0 /\ gateway = TRUE

Offer ==
    /\ phase = "run" /\ issued < MaxCommand
    /\ issued' = issued + 1
    /\ IF InboundUsed < Capacity THEN
           /\ inbound' = Append(inbound, issued')
           /\ UNCHANGED busy
       ELSE
           /\ busy' = Append(busy, issued')
           /\ UNCHANGED inbound
    /\ UNCHANGED <<outbound, finished, phase, batch, held, gateway>>

StartBatch ==
    /\ phase = "run" /\ Len(batch) = 0 /\ held = 0 /\ Len(inbound) > 0
    /\ \E n \in 1..Len(inbound) :
           /\ batch' = SubSeq(inbound, 1, n)
           /\ inbound' = SubSeq(inbound, n + 1, Len(inbound))
    /\ UNCHANGED <<outbound, finished, issued, busy, phase, held, gateway>>

\* Each callback emits to outbound while all slots in the active batch stay held.
Publish ==
    /\ Len(batch) > 0 /\ Len(outbound) < Capacity
    /\ outbound' = Append(outbound, Head(batch))
    /\ batch' = Tail(batch)
    /\ held' = held + 1
    /\ UNCHANGED <<inbound, finished, issued, busy, phase, gateway>>

\* ConsumeBatch releases every slot in the batch only after all callbacks return.
FinishBatch ==
    /\ Len(batch) = 0 /\ held > 0
    /\ held' = 0
    /\ UNCHANGED <<inbound, outbound, finished, issued, busy, phase, batch, gateway>>

Drain ==
    /\ gateway /\ Len(outbound) > 0
    /\ finished' = Append(finished, Head(outbound))
    /\ outbound' = Tail(outbound)
    /\ UNCHANGED <<inbound, issued, busy, phase, batch, held, gateway>>

RequestStop ==
    /\ phase = "run"
    /\ phase' = "stop"
    /\ UNCHANGED <<inbound, outbound, finished, issued, busy, batch, held, gateway>>

Join ==
    /\ phase = "stop" /\ Len(batch) = 0 /\ held = 0
    /\ phase' = "joined"
    /\ UNCHANGED <<inbound, outbound, finished, issued, busy, batch, held, gateway>>

StopGateway ==
    /\ gateway /\ (phase = "joined" \/ (EarlyStop /\ phase = "stop"))
    /\ gateway' = FALSE
    /\ UNCHANGED <<inbound, outbound, finished, issued, busy, phase, batch, held>>

Next == Offer \/ StartBatch \/ Publish \/ FinishBatch \/ Drain
        \/ RequestStop \/ Join \/ StopGateway \/ UNCHANGED State

Spec == Init /\ [][Next]_State /\ WF_State(Publish) /\ WF_State(FinishBatch)
        /\ WF_State(Drain) /\ WF_State(Join) /\ WF_State(StopGateway)

InOrder(xs) == \A i, j \in 1..Len(xs) : i < j => xs[i] < xs[j]
Accepted == finished \o outbound \o batch \o inbound
QueueSafe ==
    /\ InboundUsed <= Capacity /\ Len(outbound) <= Capacity
    /\ InOrder(Accepted)
    /\ \A i \in 1..Len(busy), j \in 1..Len(Accepted) : busy[i] # Accepted[j]
    /\ Len(busy) + Len(Accepted) = issued

DrainPath == gateway \/ (Len(batch) = 0 /\ held = 0)
ShutdownProgress == (phase = "stop") ~> (phase = "joined" /\ ~gateway)
===============================================================================
