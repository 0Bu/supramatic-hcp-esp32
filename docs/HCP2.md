# HCP2

The drive is the Modbus RTU master. The accessory responds at address 2.
The ULP transport owns GPIO5/6 across HP software resets. The UART transport
uses the same decoder and command policy.

| Request | Behavior |
| --- | --- |
| `0x17`, read `0x9CB9`, write `0x9C41`, five reads | Scan reply |
| Same block, eight reads, opcode `0x03`, at most two writes | Status reply, at most one action |
| Same block, two reads | Neutral reply or recognized transfer acknowledgement |
| Broadcast `0x10`, start `0x9D31` | Observe state, position, lamp and drive fault |
| Invalid CRC, foreign address or response echo | Discard |

Open is `0x0110`, Close is `0x0120`, Stop is `0x0140`. The lamp uses one
`0x0800/0x0200` toggle when fresh observed state differs from the target.
The action gap is at least 500 ms. Motion intents expire after two seconds
and lamp intents after three. They are consumed once.
The ULP also requires a short lease from the main processor. When that lease
expires, renewing it retires outstanding commands even if no bus frame
arrived during the gap. A new request can then be admitted.

The HP planner combines rapid absolute targets. Reversal waits for Stop,
fresh rest feedback and a one-second pause, and any observed end of travel
starts the same one-second pause before a new direction pulse. Transient
end-of-close broadcasts carrying `0x42xx` (`Closed | Closing` while braking into
the closed end-stop) remain `Closing` until the drive settles to `0x40xx`.

A newly reported drive fault cancels earlier motion requests. During a fault
return, an explicit Stop requested after the fault can use the next eligible
status poll once the 500 ms stop lock has elapsed. A shorter broadcast can
omit the fault register. If a poll arrives while that feedback is missing, it
retires the pending request. If a full broadcast confirms the same fault
before the poll, the Stop keeps its original deadline. The main processor records
the RTC tick when the request is made so that queueing cannot move it across
the fault. With resident motion capability 3, a Stop on the fault tick is
discarded. A fresh Stop on the next RTC tick is eligible after the normal stop
lock. On an older resident, clock rounding can also discard that first
post-fault tick. Near expiry,
the main processor compares elapsed time on both clocks and retires a movement
if the next lease would exceed its remaining budget. The lamp retains its
independent deadline.

Intermediate percentage targets
(via the Web UI drag gesture or Matter 1.5 `ClosureDimension` on EP 3) drive
closed-loop against fresh `position_200` broadcasts and issue a single `0x0140`
Stop with a small velocity-bounded braking lead without automatic reversal. The
low-level owner retains the start window for a direction already sent. If the
main processor misses broadcasts that could have contained a new drive fault,
it cancels the intermediate target. Continuing then requires a new request.
A confirmed end of travel retires a waiting Stop. Inhibition retires queued
and unread intents before the owner acknowledges drain. OTA uses neutral replies through
probation.

HomeKit writes only open or closed targets. An opposite HomeKit write during
travel or an outstanding start—or any HomeKit write during externally started
half-open or vent travel—requests Stop only without queuing a follow-up target.
The accessory restores
the last confirmed travel target for the tile. A new write after the door
stops may request either direction and uses the same pulse pacing.

HAP reports physical state. Fresh general drive fault is the conservative
obstruction proxy. E4 B1 force limitation in either direction set register
6 bit `0x1000`; other faults may use the same bit. Stale feedback becomes
unavailable. [Validation](VALIDATION.md) and [protocol attribution](REUSE.md).
