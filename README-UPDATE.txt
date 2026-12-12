Update 11: Network Synchronization Fixes
========================================

This update fixes critical network synchronization bugs that affected co-op gameplay.

Changes
--------

- **Host takes damage from guest shots** (Fixed: applyShot now processes host's ped)
  Previously, when the guest shot at the host, the host's ped was skipped in applyShot, 
  preventing damage. Now the host takes damage correctly.

- **Guest healing via hospital/ambulance works** (Fixed: apply guest's local healing to host's copy)
  Previously, the host's snapshots overrode the guest's local health, preventing healing.
  Now when the guest heals locally (hospital/ambulance), it propagates to the host's copy.

- **Guest's gun visible to host** (Fixed: sync weapon to guest puppet)
  Previously, the guest's weapon wasn't applied to their puppet ped on the host side.
  Now the guest's equipped weapon is visible to the host.

- **Wanted level affects guest and cops attack** (Fixed: sync wanted level, allow cop spawn)
  Previously, the guest's wanted level wasn't synced, and cops wouldn't attack them.
  Now the wanted level is synced, and cops will attack the guest when they have a wanted level.

Technical Details
------------------

- Added `wantedLevel` field to PlayerState protocol and sync between players
- Modified `applyShot` to not skip host's ped when guest shoots
- Enhanced `sendSnapshot` to apply guest's local healing to host's copy
- Added weapon setting to `updateRemotePlayer` for guest puppet
- Updated `visitorMode` to sync wanted level and allow ped spawning when wanted > 0

Both players need this update for the fixes to work.

Installation
------------

1. Extract this zip over your existing VCS-Coop folder
2. Run "Update the build" in the launcher
3. Launch the game

The launcher will rebuild the game from the updated source code.

Known Issues
------------

- Pickups, ghost vehicles, and gate/collision sync remain unchanged due to complexity
- Testing was limited due to lack of PS2 recomp toolchain
- Risk of regressions in complex network sync system without testing