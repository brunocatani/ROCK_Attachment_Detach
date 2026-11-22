#pragma once

/*
 * Attachment Detach: the support hand grips a suppressor, muzzle device or
 * scope on the equipped gun and pulls its trigger. The weapon instance loses
 * that object mod, as a workbench removal does, and the part lands in that
 * hand as its loose mod, showing the part's own model.
 *
 * ROCK does the physical part: WeaponParts getGripState names the gripped
 * part and its object mod, Input's support-trigger lease gives the press,
 * Weapon unequipWeapon / requestInventoryEquip take the weapon out of the
 * firing hand and back, Grab requestInventoryItemGrab puts the loose mod into
 * the support hand, and WeaponParts setLooseItemModels makes every loose mod
 * of a detachable part show that part's model with collision built from
 * it. This addon owns which parts detach (parts ROCK classifies as muzzle
 * devices, scopes, sights, lasers or flashlights that have a model and a
 * loose mod), the stack
 * write that removes the object mod (NativeMods.h) and the order of the
 * steps. The parts it has learned are kept in its co-save.
 *
 * Attach is the reverse: a hand holds a loose part at the slot of the gun in
 * the other hand where the workbench's fit test accepts it, and pulls its
 * trigger. Grab requestHeldInventoryStash puts the part into the inventory,
 * the stack write attaches it (the part it replaces returns to the
 * inventory), and the weapon goes back into the firing hand. A label follows
 * a held part and a marker shows its slot (PartPresentation.h).
 *
 * Thread model: everything here runs on the game's main thread (F4SE
 * messages, F4SE serialization callbacks and ROCK's frame callback), so
 * nothing here is locked. Only the label's draw runs on the render thread
 * (PartPresentation.h).
 */
namespace rock_attachment_detach
{
    // Binds ROCK and registers the loose item models. Repeats only what has
    // not succeeded yet, so each session start can call it.
    void start() noexcept;

    // Registers the co-save of the learned parts (F4SE Load).
    bool installSerialization() noexcept;

    // Forgets a detach in progress (a game load or a new game).
    void reset() noexcept;
}
