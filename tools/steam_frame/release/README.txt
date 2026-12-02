God Hand VR @VERSION@ for Steam Frame
=====================================

God Hand in VR on the Steam Frame. It's my port of God Hand: Rearmed, the
native PC build of the PS2 game made by recompiling the game's own code.

You need your own disc image of God Hand: the USA release, SLUS-21503. It has
to be that exact version (its SHA-256 is
268b8e284619bb9e07d5c522d7e7cfa14cb0498623d7fba04a97d18b63bc0a7c).
No game data is in here.

Install on the Frame from a Desktop Mode terminal or over SSH:

    bash install-godhand-vr.sh --disc /path/to/your.iso

or from a computer that can SSH to the Frame:

    bash install-godhand-vr.sh --frame steamos@frame.local --disc /path/to/your.iso

Steam restarts once while it adds God Hand VR to the library. Then start it
from the library. Your disc image, saves, settings and logs live in
~/.local/share/GodHandVR on the Frame. If you leave --disc out, put the image
there yourself as disc.iso.

Running the installer again upgrades it and keeps your saves and settings.
bash install-godhand-vr.sh --uninstall takes it back out (saves and the disc
image stay).

The VR settings are in the [VR] section of ~/.local/share/GodHandVR/GHR.ini.
Hold View for a second to recentre. If the controllers don't do anything, turn
Steam Input on in the entry's Properties, under Controller.

Source: https://github.com/astromaddie/godhand-vr (built from @REVISION@)
GPL-3.0. The licenses are in GodHandVR/licenses.
