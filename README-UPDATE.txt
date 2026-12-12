VCS co-op - UPDATE 12   (co-op code version 12, protocol 4, source 0.3.12)
===========================================================================
Cumulative: everything since the first version is in here. Extract over your VCS-Coop folder, overwrite everything,
start the game's launcher and press "Update the build". BOTH players need this update (protocol 4: an older build
is refused at the join, on purpose).

New in update 12 - each player's own things are theirs now
---------------------------------------------------------
  The log's banner is itself again: it names the build that wrote it (co-op code version 12 = this update,
  protocol 4), the source fingerprint covers only the sources, and the new systems log what they do - a log
  from either player says which build ran and what it decided. (Update 11's tree carried a version that said
  "code version 10" while calling itself 0.3.11, and two stray files in src/coop that the fingerprint counted.)

  YOUR HEALTH IS YOURS. Update 10 wrote the host's view over the guest's health every frame - so a pickup, a
  hospital or an ambulance heal never stayed, and a wound the guest took on its own never stuck either (update
  11's one-way fix of that made the guest immortal instead). Now: the guest's health is its own, the host's copy
  of the guest follows the guest's reports (up and down), and a copy the host's world killed on its own - while
  the guest lives - stands back up. Pickups, hospitals and ambulances heal; deaths respawn after a 2 s pause.

  BULLETS TRAVEL BOTH WAYS. The host's own player is no longer skipped by the guest's shots (the host takes
  damage now), and the host's shots reach the guest as events - the guest takes damage too. Seated traffic is
  skipped by the ray (its matrix belongs to its car); a driving player is found by their car.

  THE GUN IN HAND, NOT THE ONE YOU OWN. The old report was the last weapon in your slots - merely owning a gun
  made the other player's copy of you hold one for ever. The report is the CURRENT slot's weapon (0 with the
  fists out): the copy draws and holsters with you.

  NO MORE SELF-DRIVING GHOST CARS. Seated peds ride their car's record now, linked to it: the other side seats
  the driver in the car (and the passenger), instead of an empty car gliding down the street. A ped whose car
  is beyond the snapshot's budget is not sent at all.

  WANTED LEVEL WORKS ON THE GUEST. Its own crimes raise its own stars (nothing stamps them down), the host's
  level raises the guest's share to it while either is wanted - and while either is, the guest's spawners open:
  cops and traffic spawn around the guest, and the cops attack it. The host's own stars stay the host's own.

  A CAR'S HEALTH IS ONE NUMBER ON BOTH SCREENS. The snapshot's car records carry it; the car the GUEST drives
  is the driver's to report and the host's copy follows - so the collisions only one world has (the base's
  gates, which the other side cannot see by design) stop denting a car twice, and a crash on either screen
  shows on both. The gates themselves are unchanged, as intended.

Please test, then send "Co-op report" from BOTH players
------------------------------------------------------
  1. Guest collects a health pickup, gets hurt, heals again (pickup / hospital / ambulance): the health STAYS.
     Guest dies (host shoots it, or the cops do): 2 s pause, respawn beside the host.
  2. Shoot each other: each player's health drops on BOTH screens (the log says "hit us" / "hit a ped").
  3. Draw and holster a gun: the other player's copy of you draws and holsters with you - nobody holds a
     phantom weapon any more.
  4. Watch the host's traffic: every moving car has its driver in it. Nobody stands in the road where a
     car left.
  5. Raise stars (either player): the guest's spawners open, cops attack the guest; clear them: quiet again.
  6. Drive through the base's gates on the guest (host sees the car hit them): the car's damage shows the
     same on both screens afterwards.
