#include "PCH.h"

#include "NativeMods.h"

#include <array>
#include <cstring>

namespace rock_attachment_detach::native_mods
{
    namespace
    {
        // Fallout4VR.exe 1.2.72, raw disassembly (audit:
        // DOCS_STORAGE/ROCK_Attachment_Detach/22-11-2026/AUDIT_wave1_mod_removal.md):
        // - 1402D7BA0 Mod::GetLooseMod: hashes the OMOD, walks the scatter table at
        //   143708EE0 and returns the entry's value. 1402DA4B0 reads the same table
        //   keyed by each OMOD of form type 0x90.
        // - 1403E3700 writes the stacks of a reference's inventory list (ref+0xF8)
        //   through compare and write functors; Papyrus RemoveModFromInventoryItem
        //   (141488A00) and 1409C10D0 call it with (actor, object, compare, write,
        //   item filter, false). ROCK's WeaponEquipTransfer uses the same entry.
        // - ModifyModDataFunctor: vtable 142D45A88 has one virtual, WriteDataImpl
        //   1401B02E0 at slot 0. On removal (+0x29 false) it removes +0x10 at
        //   index +0x28 from the stack's object-instance extra, stores "mod count
        //   decreased" into *(+0x20) and rebuilds the stack's instance data.
        constexpr std::uintptr_t kGetLooseMod = 0x2D7BA0;
        constexpr std::uintptr_t kWriteStacks = 0x3E3700;
        constexpr std::uintptr_t kModifyModDataVtable = 0x2D45A88;
        constexpr std::uintptr_t kModifyModDataWrite = 0x1B02E0;

        constexpr auto kGetLooseModBytes = std::to_array<std::uint8_t>({ 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48,
            0x8B, 0xD9, 0x48, 0x8B, 0xD1, 0x48, 0x8D, 0x4C, 0x24, 0x30, 0x45, 0x33, 0xC0 });
        constexpr auto kWriteStacksBytes = std::to_array<std::uint8_t>({ 0x48, 0x8B, 0x89, 0xF8, 0x00, 0x00, 0x00,
            0x48, 0x85, 0xC9, 0x74, 0x0E, 0x0F, 0xB6, 0x44, 0x24, 0x30, 0x88, 0x44, 0x24 });
        constexpr auto kModifyModDataWriteBytes = std::to_array<std::uint8_t>({ 0x48, 0x89, 0x5C, 0x24, 0x18, 0x55,
            0x56, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x41, 0x0F, 0xB6 });

        using GetLooseMod = RE::TESObjectMISC* (*)(const RE::BGSMod::Attachment::Mod*);
        using ItemFilter = bool (*)(RE::TESBoundObject*, RE::TESBoundObject*);
        using WriteStacks = void (*)(RE::TESObjectREFR*, RE::TESBoundObject*,
            RE::BGSInventoryItem::StackDataCompareFunctor*, RE::BGSInventoryItem::StackDataWriteFunctor*, ItemFilter,
            bool);

        // The engine's ModifyModDataFunctor, built with its own VR vtable
        // (CommonLib's class carries the flat vtable ID).
        struct alignas(8) ModifyModData
        {
            std::uintptr_t vtable{};
            bool shouldSplitStacks{ true };
            bool transferEquippedToSplitStack{ false };
            RE::BGSMod::Attachment::Mod* mod{};
            RE::TESBoundObject* foundObject{};
            bool* success{};
            std::uint8_t attachIndex{ 0xFF };
            bool attach{ false };
            bool equipLocked{ false };
        };
        static_assert(offsetof(ModifyModData, shouldSplitStacks) == 0x08);
        static_assert(offsetof(ModifyModData, mod) == 0x10);
        static_assert(offsetof(ModifyModData, foundObject) == 0x18);
        static_assert(offsetof(ModifyModData, success) == 0x20);
        static_assert(offsetof(ModifyModData, attachIndex) == 0x28);
        static_assert(offsetof(ModifyModData, attach) == 0x29);
        static_assert(offsetof(ModifyModData, equipLocked) == 0x2A);
        static_assert(sizeof(ModifyModData) == 0x30);

        class ExactStack final : public RE::BGSInventoryItem::StackDataCompareFunctor
        {
        public:
            explicit ExactStack(const RE::BGSInventoryItem::Stack* stack) noexcept : _stack(stack) {}

            bool CompareData(const RE::BGSInventoryItem::Stack& stack) override { return &stack == _stack; }

        private:
            const RE::BGSInventoryItem::Stack* _stack;
        };

        template <std::size_t N>
        bool bytesMatch(const std::uintptr_t rva, const std::array<std::uint8_t, N>& expected) noexcept
        {
            return std::memcmp(reinterpret_cast<const void*>(REL::Offset(rva).address()), expected.data(), N) == 0;
        }
    }

    bool available() noexcept
    {
        static const bool result = [] {
            const auto vtable = REL::Offset(kModifyModDataVtable).address();
            const bool ok = bytesMatch(kGetLooseMod, kGetLooseModBytes) && bytesMatch(kWriteStacks, kWriteStacksBytes) &&
                bytesMatch(kModifyModDataWrite, kModifyModDataWriteBytes) &&
                *reinterpret_cast<const std::uintptr_t*>(vtable) == REL::Offset(kModifyModDataWrite).address();
            if (!ok) {
                spdlog::error("Native mod calls do not match Fallout4VR.exe 1.2.72; detaching stays off");
            }
            return ok;
        }();
        return result;
    }

    RE::TESObjectMISC* looseModOf(const RE::BGSMod::Attachment::Mod* mod) noexcept
    {
        if (!mod || !available()) {
            return nullptr;
        }
        return reinterpret_cast<GetLooseMod>(REL::Offset(kGetLooseMod).address())(mod);
    }

    bool removeModFromStack(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon,
        const RE::BGSInventoryItem::Stack* stack, RE::BGSMod::Attachment::Mod* mod) noexcept
    {
        if (!player || !weapon || !stack || !mod || !available()) {
            return false;
        }
        bool removed = true;
        ModifyModData write{};
        write.vtable = REL::Offset(kModifyModDataVtable).address();
        write.mod = mod;
        write.success = &removed;
        ExactStack compare(stack);
        reinterpret_cast<WriteStacks>(REL::Offset(kWriteStacks).address())(player, weapon, &compare,
            reinterpret_cast<RE::BGSInventoryItem::StackDataWriteFunctor*>(&write),
            [](RE::TESBoundObject* item, RE::TESBoundObject* object) { return item == object; }, false);
        // The functor only runs on a matching stack; foundObject is its witness.
        return removed && write.foundObject == weapon;
    }

    void notifyStacksChanged(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon) noexcept
    {
        if (!player || !player->inventoryList || !weapon) {
            return;
        }
        struct Change
        {
            std::uint32_t stackID{};
            std::uint32_t count{};
        };
        std::array<Change, 32> changes{};
        std::size_t count = 0;
        {
            const RE::BSAutoReadLock lock{ player->inventoryList->rwLock };
            for (auto& item : player->inventoryList->data) {
                if (item.object != weapon) {
                    continue;
                }
                std::uint32_t stackID = 0;
                for (auto* stack = item.stackData.get(); stack && count < changes.size();
                    stack = stack->nextStack.get(), ++stackID) {
                    changes[count++] = { stackID, static_cast<std::uint32_t>(stack->GetCount()) };
                }
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            RE::BGSInventoryListEvent::Event event{};
            event.changeType = RE::BGSInventoryListEvent::Type::kChangedStack;
            event.owner = player->inventoryList->owner;
            event.objAffected = weapon;
            event.count = changes[i].count;
            event.stackID = changes[i].stackID;
            player->inventoryList->Notify(event);
        }
    }
}
