VCS co-op - UPDATE 20   (co-op code version 20, source 0.3.20)
==============================================================
Cumulative: update 19 is inside it. Extract over your VCS-Coop folder, overwrite, press "Update the build". BOTH players
need it - the protocol number changed (6): an update-20 game refuses to join an older one, cleanly, as always.
TRANSLATED ISO: run your Accept-Modified-ISO.sh again after extracting.
Tested against the headless fake game only - none of this has been seen in the real game.

New in update 20 (built on update 19)
-------------------------------------
  VEHICLES TURN THE SAME ON BOTH SIDES. The wire carried a heading only, so a car that rolled onto its roof on your
  screen stood flat on its wheels on the other player's - a flip was only a flip for one of you, and stunts could not
  be seen together. The car's whole orientation now travels the way SA:MP carried a vehicle's rotation: as a
  quaternion. The driver's report (PlayerState) carries it as four floats; the host's traffic records carry it packed
  into six bytes and two flag bits; between two reports the car is drawn mid-turn (slerp - the same interpolation the
  positions get); and it is written into the entity as all three rows of its matrix (right / forward / up), rebuilt
  from the rotation every frame so no drift can pile up. The car the guest drives, the car the host drives, and every
  parked or flying car of the traffic: pitch, rolls, flips, nose stands - what one side sees in the air, the other
  side sees too. (The steering wheel's angle still does not travel: no field for it is known.)
  THE PLAYERS STOP SLIDING. A copy used to be walked to a goal by its own game and merely pulled toward the real
  position, and whenever it fell more than 3.5 m behind (a wall between it and the goal, an objective the game
  dropped) it was teleported - the slide you kept seeing, over and over. Update 20 does the two jobs separately, the
  SA:MP way: the body is placed exactly where the reports put it, EVERY frame (drawn between the two states around
  the drawn moment, as before), and the walk objective is only kept alive - a goal far ahead that is never reached,
  re-pointed as they turn, re-ordered when they switch between walk / run / sprint - so the game keeps playing the
  right animation (idle, walk, run, sprint by the reported speed, which is what paces the anim). Nothing falls behind
  any more, because nothing walks by itself any more: the feet follow the reported position, and the animation plays
  over it.
  PROTOCOL 6 (both sides must be update 20): PlayerState grew the orientation of the vehicle the sender is in
  (16 bytes, zeros on foot); a snapshot vehicle record grew 6 bytes of packed rotation (flags bit 14); a ped's
  record is unchanged. The snapshot's worst-case budget is recomputed for the bigger records (29 -> 24 records a
  datagram).

Update 19's own notes follow.
-----------------------------
New in update 19 (built on update 18)
-------------------------------------
  THE CRASH ("free(): invalid next size", on the guest, in vcs_rsl_world's trimRecordings) - the real cause is very likely
  a heap corruption from the co-op, found by reading its loops. Update 18 fixed one (the pending scripts, whose callbacks
  added scripts while the loop held an iterator). Two more of the same kind are fixed here: the loop over the models we
  were waiting for made the other player's ped from inside the loop (which requests models: a push_back into the very
  vector being walked), and the loop over "late" cars called its callbacks the same way. Both now decide first and act
  afterwards. A host-side log line also wrote past a fixed buffer when a large number printed; it is a std::string now.
  The crash was reported in the render thread, where the damaged block was only finally noticed - if it happens again,
  `coredumpctl debug vcs`, then `bt`, is still the way to catch it.
  THE LINK "STUCK ON THIN LTO". Nothing in update 18's code can stall it (its co-op files compile in seconds); the link is
  where the whole game is optimised and compiled, normally the longest step, and it is easy to run a machine out of
  memory there (the job count was one per 2 GB; each job of the generated game needs more). Now: one ThinLTO job per
  3 GB (set at every configure), and the link's cache keeps 6 GB for  30 days (720h) instead of 1 GB for 3 days, so a later update
  only re-optimises what changed. If it still looks stuck: open a system monitor - ld.lld / clang busy means it is
  working (the first LTO link of a new tree can take well over half an hour on a small machine); swap in use or an idle
  link means out of memory: close other programs, or build without LTO:    python tools/build.py --quick
  (kept until you run  python tools/build.py --opt lto  again). The console of that build says which step it is on.
  WEAPONS: a weapon the game's read-back never agrees with (the log showed "they draw weapon 1" every second) is given
  three times, then counted as shown until they change weapons.

Update 18's own notes follow.
-----------------------------
Cumulative. Extract over your VCS-Coop folder, overwrite, press "Update the build". BOTH players need it.
TRANSLATED ISO: run your Accept-Modified-ISO.sh again after extracting.
Tested against the headless fake game only - none of this has been seen in the real game.

  STUCK CAR (guest driving) - sliding over from the passenger side never unfroze the car. It does now.
  FLYING CARS - a host riding in the guest's car made a second copy inside it; and the host's real car fought its own
      physics while the guest drove it. Both addressed.
  SLIDING - a ped that fell behind was teleported for good (your logs show it). Now 5 s, then retried; a stalled walk
      order is dropped and given again; sprinting added; no attack order while the other player is moving.
  GOD MODE - now holds against the other player too.
  GUEST CHEATS - all open. Time, weather, game speed, freeze time and clearing wanted are passed to the host.
      A car the guest spawns shows on the host once the guest drives it. Missions stay host-only.
  CYRILLIC - the F2 menu has a font with Cyrillic. A translation that swaps letters inside the game's own font will
      still read as nonsense there: send TEXT/AMERICAN.GXT (or the translated .gxt) if so.

CRASH ("free(): invalid next size") - NOT CONFIRMED FIXED. This rebuild of update 18 only hardens one spot in the
  co-op's script handling that could damage memory; nothing shows it caused your crash. If it happens again, run on
  that PC, before rebuilding:   coredumpctl debug vcs      then type:  bt      and send the output.
