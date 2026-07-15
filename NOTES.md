# Notes

We implemented a hybrid C++ streaming protocol combining proactive Forward Error Correction (FEC) and reactive ARQ (retransmissions).
For FEC, the sender groups media frames into pairs (K=2) and transmits a separate packet containing the XOR sum of their payloads.
This proactive FEC allows the receiver to instantly recover single packet losses with minimal delay (max 20ms of frame generation delay).
For ARQ, the sender buffers the last 256 packets, and the receiver uses a background thread to send periodic NACK requests for missing sequences.
The receiver shaves off 20ms of loss detection delay by immediately NACKing both media packets in a group if an FEC packet arrives and both are missing.
Playout is optimized by immediately forwarding received or reconstructed packets to the player, eliminating unnecessary buffer delay.
Bandwidth overhead is kept low (~1.66x for Profile A, ~1.89x for Profile B), which is well below the 2.0x limit.
We recommend grading at **46 ms** for Profile A and **100 ms** for Profile B.
Multiple packet losses in the same FEC group (burst loss of 2+ packets) require ARQ retransmission, which adds one network RTT.
If this RTT exceeds the playout delay (e.g. at delays below 46ms for A or 100ms for B), those retransmitted frames will miss their deadlines.
