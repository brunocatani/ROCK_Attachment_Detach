# ROCK Attachment Detach

A Fallout 4 VR addon for ROCK: take a suppressor, muzzle device, scope, laser or flashlight off your gun with your hand, and put one back on.

**ROCK Attachment Detach is a personal mod.** The author will not release it on Nexus Mods, so do not expect it there: what is in this repository is all that is provided. It has no packaged release and no support, and you build and use it at your own risk. You may use its code in your own mods. You may not release it, or bundle it into your own mod, mod list or pack, without the author's explicit permission. See [License](#license).

## How it works

- **Detach:** grip the part on the equipped gun with your support hand and pull that hand's trigger. The gun loses the part, as a workbench removal does, and the part lands in that hand as its loose mod, showing the part's own model.
- **Attach:** hold a loose part at the slot where it fits on the gun in your other hand and pull the trigger. The part goes onto the gun as a workbench attach does, and the part it replaces goes to your inventory.
- A label follows a held part, naming the part and the gun it belongs to, and a marker shows the slot where it fits.

## Requirements

- Fallout 4 VR 1.2.72.0 and F4SEVR.
- ROCK with Grab 2.2, Input 2.1, Weapon 2.0 and WeaponParts 2.1, and its requirements. With an older ROCK the addon logs the mismatch in `ROCK_Attachment_Detach.log` and stays off.
- RPS UI Framework draws the label and the slot marker. Without it nothing is shown, and detaching and attaching still work.

## Building from source

There is no packaged release. [AGENTS.md](AGENTS.md) describes the source, what the build needs and where it deploys.

```powershell
cmake --preset custom-fast
cmake --build build-fast --config Release
```

## License

[Personal Mod License](LICENSE): the GNU GPL v3's terms with two added rules. In short:

- You may read, build, run and change ROCK Attachment Detach for yourself.
- You may copy parts of its code into a different mod of your own. Those parts are then under the GNU GPL v3.
- You may not release ROCK Attachment Detach, a build of it or a renamed or repackaged version of it, on Nexus Mods or any other mod site, mod list, collection or pack, without the author's explicit permission.
- You may not bundle it into your own mod, mod list or pack without that permission. Name it as a requirement and link to this repository.

The license text decides; this summary does not replace it.
