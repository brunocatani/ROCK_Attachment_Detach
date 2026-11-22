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
 * of a muzzle or scope part show that part's model with collision built from
 * it. This addon owns which parts detach (muzzle and scope attach points with
 * a model and a loose mod), the stack write that removes the object mod
 * (NativeMods.h) and the order of the steps.
 *
 * Thread model: everything runs on the game's main thread (F4SE messages and
 * ROCK's frame callback), so nothing here is locked.
 */
namespace rock_attachment_detach
{
    // Binds ROCK and registers the loose item models. Repeats only what has
    // not succeeded yet, so each session start can call it.
    void start() noexcept;

    // Forgets a detach in progress (a game load or a new game).
    void reset() noexcept;
}
