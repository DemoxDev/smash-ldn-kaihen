# Hardware report - m2f.110: multi-packet exfil bursts lose packets at random

Field testing on real hardware, 5 sessions on 2026-12-28 against `m2f.110` (commit `0cf85ad`).
Recorded here because the repo has Issues disabled and the failure mode is consistent and looks
independent of wave geometry.

## Setup

- SW1: modded Switch 1, `nro/smash-ldn-exploit.nro` built from m2f.110 source with devkitA64 GCC 15.2.0 + bundled libnx
- SW2: stock Smash Ultimate 13.0.5 (`01006A800016E000`), hosts/joins the local wireless room
- `sdmc:/switch/kaihen.cfg`:
  - sessions A/B/C/D: `bulk_size=0x8000 pace=1 dup=1 read_size=0x1000 threads=13 wave=1 profile=2`
  - session E: same but `pace=3`
- Every session: SW2 power-cycled plus a fresh Smash process; NRO launched on SW1, `X` then `A`

## Sessions

| # | config | lines | ended at | symptom |
|---|--------|-------|----------|---------|
| A | `profile=0` (no cfg present, built-in defaults) | 3,624 | clean | M0-M2d green, no wave executed |
| B | `pace=1 ... profile=2` | 32,903 | job 479 | `HOST DIED during AAW writes` (SW2 Smash died) during M2e readback `worker=1` |
| C | `pace=1 ... profile=2` | 5,726 | job 76 | `EXFIL timeout/failed pkts=0 expect=2`, host alive, self-stopped |
| D | `pace=1 ... profile=2` | 18,689 | job 259 | `EXFIL timeout/failed pkts=1 expect=3` then `alive timeout resp=521 target=522` |
| E | `pace=3 ... profile=2` | 16,980 | job 232 | `EXFIL timeout/failed pkts=2 expect=11` then `alive timeout resp=467 target=468`, `sendto ... errno=114` |

## The pattern

Every failing job is a job that expects **more than one** exfil packet:

- `pkts=1 total=8` jobs: never lost, across roughly 1,800 jobs in these sessions
- `expect=2` -> received 0 (session C)
- `expect=3` -> received 1 (sessions B and D)
- `expect=11` -> received 2 (session E)

`pace` is not the variable:

- session D (`pace=1`) passed the 11-packet job: `job232 EXFIL ok pkts=11 total=1268`, and died later on a 3-packet job
- session E (`pace=3`) died on that same 11-packet job, receiving 2 of 11

Slowing the write pacing made it die **earlier**, not later. The loss looks random per multi-packet
burst rather than throughput-related. Single-packet exfil (`alive`, `pre-rop alive`, most `M2a`
ops) is solid; this is specific to batched exfil waits.

## Session B: the closest thing to a wave verdict so far

`pace=1`, wave #1 started at `job 230` (`pin_cached=0 abort_ctrl=1`):

```
M2f gap verify[readback] profile=positive reasons=0xcf4 overlap=0
M2f gap reason backslash-control-result / ordinary-gap-request / deferred-seed-result /
              guard-result / filler-result / not-restored-or-joined / pinning-window-miss
M2f wave summary waves=1 pin_wave=1 pin=0 pin_h=670165 moves=1 overlap=0 win=0 thr=0
                 canary=0/1 trig=3fffff/0 native=0/0/0 commit=0 hole=3fffff clr=0 pre=0
                 margins(ts-pc,ce-pe)=22158,-23424
M2f spans ... hole_end=-456657314 ... liveG=0
M2f wave decision next=3 close_pin=0 pin_cached=0 pin_att=1 copy_att=0
M2f pin qualify exhausted -> opening candidate unqualified
```

Wave #1 never armed a hole (`hole=3fffff`, hole/guard/trigger spans all empty, `liveG=0`), and
one prepared group charged backwards:

```
group allocated before5=34b3c0 held5=350210 delta=-20048 expect=12272
```

while the two other groups charged `+12160` against `expect=12272` (about 99%). So the seven gap
reasons in wave #1 read as "the held roles never existed", not a timing-margin miss.

The fallback then opened a fresh candidate (`pin_h=0 cand_h=680173`) and ran a second, real
positive wave at `job 397` (`abort_ctrl=0`):

```
M2d wave start #2 workers=13 job=397 pin_cached=1 abort_ctrl=0 hole_size=0x10000
all 13 roles joined with timings:
  role0 commit 311225 / role1 hole 121101 / role2-5 tail0-3 ~303-304k /
  role6 canary 203729 / role7 filler0 181343 / role8 filler1 197225 /
  role9 pin 9371 (+clearReport 624, preRelease 516, release 3252) /
  role10 guard0 167224 / role11 guard1 166114 / role12 trigger 86447
M2f hole output nonzero=979 head=50000000 00000000 38031919 04000000   <- equals the candidate prime
M2d worker 0 verified flag=01 gate=01
M2e reply pin/clear/preRelease result=0
counters clear0=15bb000 pre0=15cb000 d0=65536 clear5=345170 pre5=345170 d5=0
```

Then SW2 died on the next readback (`job 479`, `HOST DIED during AAW writes`), so there is
**no `wave summary` and no `alias_hit` for wave #2** - we never got `win`/`canary`/`alias` for the
wave that actually ran.

Notable: this is the first time on hardware that a hole read returned our own candidate prime
instead of original file content (earlier m2f.99-110 runs were all `orig=1`). Whether that is a
real positive hit or a same-page leftover cannot be told apart without the summary fields.

## Smaller observations

- The `M1 transport ok ... write=... KB/s total=... KB/s` summary line is present when
  `profile=0` (session A: `bytes=0x4000 first_bad=-1 write=6.3 KB/s total=0.8 KB/s`) but never
  printed in the `profile=2` sessions. If that line is gated on profile, it hides M1 throughput
  for exactly the runs that matter.
- Session A's reported M1 throughput (0.8 KB/s total) would make a 36 MiB staging phase take many
  hours. Presumably that is the `bulk_size=0x4000 pace=3` default and `0x8000/pace=1` is much
  better, but we have no number for it because of the point above.
- Recovery rules confirmed: after `HOST DIED` or `alive timeout`, SW2 needs a full power cycle plus
  a fresh Smash process; relaunching the NRO alone is not enough.

## Questions

1. Is the multi-packet exfil wait supposed to tolerate loss, or is it strict (`expect=N`) by design?
   If strict, is `dup` the intended compensation, or is retrying the whole job the intended path?
2. Is there a recommended cfg for long `profile=2` runs, or is `0x8000/1/1/13/1/2` still the
   intended production setting?
3. For `delta=-20048 expect=12272` on the group charge: is a negative c5 delta a known
   "reservation did not land" signal (retry the group), or does it point at a bug in the group
   prepare path?

Full logs are available on request (session B is 32,903 lines / 2.1 MB, session E 1.1 MB).
