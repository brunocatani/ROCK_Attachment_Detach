#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/*
 * The engine calls the detach and attach need, all verified on Fallout4VR.exe
 * 1.2.72 (raw-disassembly witnesses beside each call in NativeMods.cpp).
 * available() checks their live bytes once; nothing here is used when it
 * fails.
 */
namespace rock_attachment_detach::native_mods
{
    // Keyword types of the engine's typed keyword table.
    inline constexpr std::uint32_t kAttachPointKeyword = 2;
    inline constexpr std::uint32_t kModAssociationKeyword = 5;

    // Every entry point and vtable this file uses matches the expected bytes.
    [[nodiscard]] bool available() noexcept;

    // The loose mod (misc item) an object mod becomes when it is taken off,
    // or null.
    [[nodiscard]] RE::TESObjectMISC* looseModOf(const RE::BGSMod::Attachment::Mod* mod) noexcept;

    // The keyword of `type` at `index` of the engine's typed keyword table, or
    // null. Object mods store their attach point (type 2) and target keywords
    // (type 5) as such indices.
    [[nodiscard]] RE::BGSKeyword* typedKeyword(std::uint32_t type, std::uint16_t index) noexcept;

    // The attach point keyword an object mod goes into, or null.
    [[nodiscard]] RE::BGSKeyword* attachPointOf(const RE::BGSMod::Attachment::Mod* mod) noexcept;

    // The target keyword indices (type 5, "ma_" keywords) an item needs all of
    // for mod to go on it; empty when the mod names none.
    [[nodiscard]] std::span<const std::uint16_t> targetKeywordIndices(const RE::BGSMod::Attachment::Mod* mod) noexcept;

    // The workbench's test: mod may go on `object` whose stack carries
    // `extra` (target form type, target keywords, and an attach point the
    // object or one of the stack's mods offers).
    [[nodiscard]] bool modFits(const RE::BGSMod::Attachment::Mod* mod, RE::TESBoundObject* object,
        RE::ExtraDataList* extra) noexcept;

    // Removes mod from exactly the player's stack `stack` of `weapon` and
    // rebuilds that stack's instance data, as the workbench and Papyrus
    // RemoveModFromInventoryItem do. A stack of several copies is split and
    // only one copy changes. True when the engine reports the mod removed.
    // Main thread; the inventory lock must not be held.
    [[nodiscard]] bool removeModFromStack(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon,
        const RE::BGSInventoryItem::Stack* stack, RE::BGSMod::Attachment::Mod* mod) noexcept;

    // Attaches mod to exactly that stack as the workbench does: the mod in
    // the same attach point is replaced, mods left without an attach point
    // are dropped, and the instance data is rebuilt. True when the stack
    // carries mod afterwards. Main thread; the inventory lock must not be held.
    [[nodiscard]] bool attachModToStack(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon,
        const RE::BGSInventoryItem::Stack* stack, RE::BGSMod::Attachment::Mod* mod) noexcept;

    // Tells the Pip-Boy that the weapon's stacks changed (the stack write
    // sends no inventory event).
    void notifyStacksChanged(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon) noexcept;

    // The connect points a part model plugs into ("C-Muzzle"), from the
    // BSConnectPoint::Children ("CPT") of the model's root or a node up to
    // three levels below it, and that node: the part model's root, which the
    // engine places on the gun's matching "P-" connect point.
    struct ChildPoints
    {
        std::vector<std::string> names;
        const RE::NiAVObject* modelRoot{ nullptr };
    };
    [[nodiscard]] ChildPoints childConnectPoints(const RE::NiAVObject* root);

    // World transform of the gun's connect point `name` ("P-Muzzle"): the
    // node of that name while a part fills the slot, otherwise the point of
    // that name in a BSConnectPoint::Parents ("CPA") of the gun's models,
    // which the engine turns into that node only when a part attaches.
    [[nodiscard]] std::optional<RE::NiTransform> connectPointWorld(RE::NiAVObject* gun, std::string_view name);
}
