#pragma once

/*
 * The engine calls the detach needs, all verified on Fallout4VR.exe 1.2.72
 * (raw-disassembly witnesses beside each call in NativeMods.cpp). available()
 * checks their live bytes once; nothing here is used when it fails.
 */
namespace rock_attachment_detach::native_mods
{
    // Every entry point and vtable this file uses matches the expected bytes.
    [[nodiscard]] bool available() noexcept;

    // The loose mod (misc item) an object mod becomes when it is taken off,
    // or null.
    [[nodiscard]] RE::TESObjectMISC* looseModOf(const RE::BGSMod::Attachment::Mod* mod) noexcept;

    // Removes mod from exactly the player's stack `stack` of `weapon` and
    // rebuilds that stack's instance data, as the workbench and Papyrus
    // RemoveModFromInventoryItem do. A stack of several copies is split and
    // only one copy changes. True when the engine reports the mod removed.
    // Main thread; the inventory lock must not be held.
    [[nodiscard]] bool removeModFromStack(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon,
        const RE::BGSInventoryItem::Stack* stack, RE::BGSMod::Attachment::Mod* mod) noexcept;

    // Tells the Pip-Boy that the weapon's stacks changed (the stack write
    // sends no inventory event).
    void notifyStacksChanged(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon) noexcept;
}
