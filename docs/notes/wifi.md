# Local wireless: notes

arqNDS's wifi chip is its own code (`src/wifi.c`), and local wireless between copies is too
(`src/link.c`). These notes say where the behaviour came from. melonDS's wifi model was read for
notes only, for points GBATEK leaves open; none of its code is copied.

## Sources

- GBATEK, the "DS Wifi" pages: the registers, the RX ring (`W_RXBUF_*`), the hardware TX and RX
  headers, the receive filter, the multiplay master and slave flowcharts (CMD, REPLY1/REPLY2, the
  CMD acknowledgement and its error bits, `W_CMD_COUNT`, `W_CMD_REPLYTIME`), Nintendo's beacons,
  and the slot registers' bit 13 (clear: the sequence number comes from `W_TX_SEQNO`).
- melonDS, read for two things GBATEK doesn't settle: a station takes the host's microsecond count
  from each beacon carrying its own BSSID (as 802.11 stations keep their clocks together), and a
  received frame reports a strong signal.

## What the link does

- Every copy on the channel maps one file. Each writes the time it has reached (console time plus an
  offset fixed when it joined) and the frames it sends; each reads the others'.
- The copies keep step every 32 microseconds. Before running a step, a copy waits until the others
  are no more than 64 microseconds behind its start. A frame is heard at least a preamble (96
  microseconds) after it is sent, so every frame is known before it is heard, at the same time on
  every copy. A linked run is as repeatable as one alone.
- A unicast frame is acknowledged 10 microseconds after it ends by the copy it was for (if that copy
  took it in), and the sender's transfer is done once the acknowledgement comes or the retries run
  out. Only then is TX done (IRQ1) raised. A host that checked its result at the end of the frame
  saw it unfinished and refused the next step of joining.
- A multiplay command makes each slave in its bits send its reply in its slot (or an empty reply
  when none is set up). The master acknowledges the replies with the slaves that didn't answer.
- Copies started from the same firmware would share its MAC address, so each one after the first
  gets another last byte, in memory only.
- Unlinked, none of this runs. Only the sequence-number fix changes a run alone.

## DS Download Play

- GBATEK's "DS Download Play" page gives the exchange: name request (command 01, replies 07 with
  the user's name in pieces), the RSA frame (command 03, reply 08), data packets (command 04, reply
  09 with the next packet wanted), then the end (05). A slave arms each reply in W_TXBUF_REPLY1 and
  double-buffers them, choosing the next buffer from W_TXBUF_REPLY2 in its transmit-start handler.
  melonDS (read for notes) agrees that a command takes REPLY1 into REPLY2 and clears REPLY1, so a
  reply that wasn't armed goes out empty (frame control 0158h) and leaves REPLY2 at 0.
- The firmware's download tool halts with IRQs off in CPSR between replies. Waking is a level
  (IE & IF), so a halt entered with one already requested ends at once; arqNDS halted anyway, slept
  through the next reply slots, and the tool lost track of its buffers. Fixed for both CPUs.
- A host that answers a frame at once (an authentication request, in a puzzle game's and a
  platformer's Download Play) started its answer while its own acknowledgement of that frame was
  still on the air; the downloading console heard both collide, eight times, and gave up. Carrier
  sense now counts this copy's own frame as well as those it hears.
- Over TCP, a copy waiting for another to run past its frame, and that other copy holding back until
  the first caught up to its time, waited on each other for two seconds, after which each went on
  without the other (the link now prints when it gives up on a copy). A copy no longer holds back for
  one that is waiting on it to run past its frame (owed).

## Checked

- Two test cards (`master` and `slave`, made for this): 599 of 599 commands answered, payloads
  carried both ways, every unicast frame acknowledged. Two runs match byte for byte, with `ndsrun`
  and with the libretro core.
- The firmware's chat program: one copy opens a room, the other sees it, joins, and a message sent
  from it shows on both. Two runs match byte for byte.
