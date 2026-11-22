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
        //   decreased" into *(+0x20) and rebuilds the stack's instance data. On
        //   attach (+0x29 true) it calls 14003CBA0(extra, mod, index +0x28, 1, 1),
        //   which first removes the non-collection mods of the same attach point
        //   (mod+0xC0) and index, then drops mods no attach parent offers
        //   (14003D270 with 14015B790(object)) and ANDs "the stack carries mod"
        //   (14003CFE0) into *(+0x20).
        // - 140553B90 returns the keyword at (type, index) of the typed keyword
        //   table at 145A3BA40 (18 types, BSTArray stride 0x18). 14003CBA0,
        //   1402D7940 and the ExamineMenu filter 140BBF6F0 call it with type 2 and
        //   the OMOD's attach point index at +0xC0.
        // - 1402D9510 looks an OMOD up in the side table at 143708ED8 and returns
        //   its target keyword array { u16* indices; u32 count }; 1402DA6F0 reads
        //   it as type-5 indices and requires the item to have every keyword.
        // - 1402D7940 (mod, object, extra list) is the workbench's fit test: the
        //   ExamineMenu filter 140BBF6F0 calls it for each candidate OMOD. It
        //   checks the target form type (+0xC2 against object+0x1A), the target
        //   keywords, and the attach point in the object's attach parents or in
        //   those of a mod in the extra list's object-instance extra.
        // - BSConnectPoint::Children (vtable 142E823B8; factory 141DEF090 and
        //   LoadBinary 141DEEE40, slot 29): BSTArray<BSFixedString> of point names
        //   at +0x18 (count at +0x28), skinned flag at +0x30.
        // - BSConnectPoint::Parents (vtable 142E82538; factory 141DEFEC0 and
        //   LoadBinary 141DEFB60, slot 29): BSTArray of point pointers at +0x18
        //   (count at +0x28). Each point (0x38 bytes, refcount at +0x00, read by
        //   141DEF420): parent node name +0x08 (empty: the node carrying the
        //   extra data), point name +0x10, rotation (w, x, y, z) +0x18,
        //   translation +0x28, scale +0x34.
        constexpr std::uintptr_t kGetLooseMod = 0x2D7BA0;
        constexpr std::uintptr_t kWriteStacks = 0x3E3700;
        constexpr std::uintptr_t kModifyModDataVtable = 0x2D45A88;
        constexpr std::uintptr_t kModifyModDataWrite = 0x1B02E0;
        constexpr std::uintptr_t kTypedKeyword = 0x553B90;
        constexpr std::uintptr_t kTargetKeywords = 0x2D9510;
        constexpr std::uintptr_t kModFits = 0x2D7940;
        constexpr std::uintptr_t kConnectChildrenVtable = 0x2E823B8;
        constexpr std::uintptr_t kConnectChildrenLoad = 0x1DEEE40;
        constexpr std::uintptr_t kConnectParentsVtable = 0x2E82538;
        constexpr std::uintptr_t kConnectParentsLoad = 0x1DEFB60;

        constexpr auto kGetLooseModBytes = std::to_array<std::uint8_t>({ 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48,
            0x8B, 0xD9, 0x48, 0x8B, 0xD1, 0x48, 0x8D, 0x4C, 0x24, 0x30, 0x45, 0x33, 0xC0 });
        constexpr auto kWriteStacksBytes = std::to_array<std::uint8_t>({ 0x48, 0x8B, 0x89, 0xF8, 0x00, 0x00, 0x00,
            0x48, 0x85, 0xC9, 0x74, 0x0E, 0x0F, 0xB6, 0x44, 0x24, 0x30, 0x88, 0x44, 0x24 });
        constexpr auto kModifyModDataWriteBytes = std::to_array<std::uint8_t>({ 0x48, 0x89, 0x5C, 0x24, 0x18, 0x55,
            0x56, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x41, 0x0F, 0xB6 });

        constexpr auto kTypedKeywordBytes =
            std::to_array<std::uint8_t>({ 0x8D, 0x41, 0xFF, 0x83, 0xF8, 0x11, 0x77, 0x2C, 0x48, 0x63, 0xC1 });
        constexpr auto kTargetKeywordsBytes = std::to_array<std::uint8_t>({ 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48,
            0x8B, 0xD9, 0x48, 0x8B, 0xD1, 0x48, 0x8D, 0x4C, 0x24, 0x30, 0x45, 0x33, 0xC0 });
        constexpr auto kModFitsBytes = std::to_array<std::uint8_t>({ 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74,
            0x24, 0x18, 0x55, 0x57, 0x41, 0x56, 0x48, 0x8B, 0xEC, 0x48, 0x83, 0xEC });

        using GetLooseMod = RE::TESObjectMISC* (*)(const RE::BGSMod::Attachment::Mod*);
        using TypedKeyword = RE::BGSKeyword* (*)(std::uint32_t, std::uint16_t);
        struct KeywordIndices
        {
            const std::uint16_t* indices;
            std::uint32_t count;
        };
        using TargetKeywords = const KeywordIndices* (*)(const RE::BGSMod::Attachment::Mod*);
        using ModFits = bool (*)(const RE::BGSMod::Attachment::Mod*, RE::TESBoundObject*, RE::ExtraDataList*);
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
            const auto children = REL::Offset(kConnectChildrenVtable).address();
            const bool ok = bytesMatch(kGetLooseMod, kGetLooseModBytes) && bytesMatch(kWriteStacks, kWriteStacksBytes) &&
                bytesMatch(kModifyModDataWrite, kModifyModDataWriteBytes) &&
                *reinterpret_cast<const std::uintptr_t*>(vtable) == REL::Offset(kModifyModDataWrite).address() &&
                bytesMatch(kTypedKeyword, kTypedKeywordBytes) && bytesMatch(kTargetKeywords, kTargetKeywordsBytes) &&
                bytesMatch(kModFits, kModFitsBytes) &&
                reinterpret_cast<const std::uintptr_t*>(children)[29] == REL::Offset(kConnectChildrenLoad).address() &&
                reinterpret_cast<const std::uintptr_t*>(REL::Offset(kConnectParentsVtable).address())[29] ==
                    REL::Offset(kConnectParentsLoad).address();
            if (!ok) {
                spdlog::error("Native mod calls do not match Fallout4VR.exe 1.2.72; detaching and attaching stay off");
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

    RE::BGSKeyword* typedKeyword(const std::uint32_t type, const std::uint16_t index) noexcept
    {
        if (!available()) {
            return nullptr;
        }
        return reinterpret_cast<TypedKeyword>(REL::Offset(kTypedKeyword).address())(type, index);
    }

    RE::BGSKeyword* attachPointOf(const RE::BGSMod::Attachment::Mod* mod) noexcept
    {
        return mod ? typedKeyword(kAttachPointKeyword, mod->attachPoint.keywordIndex) : nullptr;
    }

    std::span<const std::uint16_t> targetKeywordIndices(const RE::BGSMod::Attachment::Mod* mod) noexcept
    {
        if (!mod || !available()) {
            return {};
        }
        const auto* keywords = reinterpret_cast<TargetKeywords>(REL::Offset(kTargetKeywords).address())(mod);
        if (!keywords || !keywords->indices) {
            return {};
        }
        return { keywords->indices, keywords->count };
    }

    bool modFits(const RE::BGSMod::Attachment::Mod* mod, RE::TESBoundObject* object, RE::ExtraDataList* extra) noexcept
    {
        if (!mod || !object || !extra || !available()) {
            return false;
        }
        return reinterpret_cast<ModFits>(REL::Offset(kModFits).address())(mod, object, extra);
    }

    namespace
    {
        // One stack write of mod; attach or removal by the functor's flag.
        bool writeStack(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon, const RE::BGSInventoryItem::Stack* stack,
            RE::BGSMod::Attachment::Mod* mod, const bool attach) noexcept
        {
            if (!player || !weapon || !stack || !mod || !available()) {
                return false;
            }
            bool success = true;
            ModifyModData write{};
            write.vtable = REL::Offset(kModifyModDataVtable).address();
            write.mod = mod;
            write.success = &success;
            write.attach = attach;
            if (attach) {
                // Index 0, the rank every mod of a loaded instance carries.
                write.attachIndex = 0;
            }
            ExactStack compare(stack);
            reinterpret_cast<WriteStacks>(REL::Offset(kWriteStacks).address())(player, weapon, &compare,
                reinterpret_cast<RE::BGSInventoryItem::StackDataWriteFunctor*>(&write),
                [](RE::TESBoundObject* item, RE::TESBoundObject* object) { return item == object; }, false);
            // The functor only runs on a matching stack; foundObject is its witness.
            return success && write.foundObject == weapon;
        }

        void collectChildPoints(const RE::NiAVObject* object, const int depth, ChildPoints& points)
        {
            auto& names = points.names;
            if (!object || !names.empty()) {
                return;
            }
            if (object->extra) {
                const auto vtable = REL::Offset(kConnectChildrenVtable).address();
                for (auto* extra : *object->extra) {
                    if (!extra || *reinterpret_cast<const std::uintptr_t*>(extra) != vtable) {
                        continue;
                    }
                    const auto* bytes = reinterpret_cast<const std::uint8_t*>(extra);
                    const auto* strings = *reinterpret_cast<const RE::BSFixedString* const*>(bytes + 0x18);
                    const auto count = *reinterpret_cast<const std::uint32_t*>(bytes + 0x28);
                    for (std::uint32_t i = 0; strings && i < count && i < 16; ++i) {
                        if (const char* name = strings[i].c_str(); name && *name) {
                            names.emplace_back(name);
                        }
                    }
                    points.modelRoot = object;
                    return;
                }
            }
            const auto* node = depth > 0 ? const_cast<RE::NiAVObject*>(object)->IsNode() : nullptr;
            if (!node) {
                return;
            }
            for (const auto& child : node->children) {
                collectChildPoints(child.get(), depth - 1, points);
            }
        }
    }

    bool removeModFromStack(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon,
        const RE::BGSInventoryItem::Stack* stack, RE::BGSMod::Attachment::Mod* mod) noexcept
    {
        return writeStack(player, weapon, stack, mod, false);
    }

    bool attachModToStack(RE::PlayerCharacter* player, RE::TESObjectWEAP* weapon,
        const RE::BGSInventoryItem::Stack* stack, RE::BGSMod::Attachment::Mod* mod) noexcept
    {
        return writeStack(player, weapon, stack, mod, true);
    }

    namespace
    {
        [[nodiscard]] RE::NiAVObject* findNamed(RE::NiAVObject* object, const std::string_view name, const int depth)
        {
            if (!object) {
                return nullptr;
            }
            if (const char* own = object->name.c_str(); own && name == own) {
                return object;
            }
            auto* node = depth > 0 ? object->IsNode() : nullptr;
            if (!node) {
                return nullptr;
            }
            for (const auto& child : node->children) {
                if (auto* found = findNamed(child.get(), name, depth - 1)) {
                    return found;
                }
            }
            return nullptr;
        }

        struct ParentPoint
        {
            std::uint32_t refCount;
            std::uint32_t pad;
            RE::BSFixedString parent;
            RE::BSFixedString name;
            float rotation[4];
            float translation[3];
            float scale;
        };
        static_assert(offsetof(ParentPoint, parent) == 0x08);
        static_assert(offsetof(ParentPoint, name) == 0x10);
        static_assert(offsetof(ParentPoint, rotation) == 0x18);
        static_assert(offsetof(ParentPoint, translation) == 0x28);
        static_assert(offsetof(ParentPoint, scale) == 0x34);
        static_assert(sizeof(ParentPoint) == 0x38);

        // A NIF quaternion (w, x, y, z) as the engine stores it in a rotation
        // (Gamebryo's NiQuaternion::ToRotation).
        [[nodiscard]] RE::NiMatrix3 rotationOf(const float (&q)[4]) noexcept
        {
            const float w = q[0], x = q[1], y = q[2], z = q[3];
            RE::NiMatrix3 m{};
            m.entry[0] = { 1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y), 0 };
            m.entry[1] = { 2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x), 0 };
            m.entry[2] = { 2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y), 0 };
            return m;
        }

        [[nodiscard]] std::optional<RE::NiTransform> parentPointWorld(RE::NiAVObject* object, const std::string_view name,
            const int depth)
        {
            if (!object) {
                return std::nullopt;
            }
            if (object->extra) {
                const auto vtable = REL::Offset(kConnectParentsVtable).address();
                for (auto* extra : *object->extra) {
                    if (!extra || *reinterpret_cast<const std::uintptr_t*>(extra) != vtable) {
                        continue;
                    }
                    const auto* bytes = reinterpret_cast<const std::uint8_t*>(extra);
                    const auto* points = *reinterpret_cast<const ParentPoint* const* const*>(bytes + 0x18);
                    const auto count = *reinterpret_cast<const std::uint32_t*>(bytes + 0x28);
                    for (std::uint32_t i = 0; points && i < count && i < 64; ++i) {
                        const auto* point = points[i];
                        const char* pointName = point ? point->name.c_str() : nullptr;
                        if (!pointName || name != pointName) {
                            continue;
                        }
                        const char* parentName = point->parent.c_str();
                        auto* parent = parentName && *parentName ? findNamed(object, parentName, 8) : object;
                        if (!parent) {
                            continue;
                        }
                        const RE::NiPoint3 local{ point->translation[0], point->translation[1], point->translation[2] };
                        RE::NiTransform world{};
                        // Stored rotations map a local vector to world through
                        // their transpose (ROCK's TransformMath), and a child's
                        // stored world rotation is its local one times its parent's.
                        world.translate = parent->world.translate +
                            parent->world.rotate.Transpose() * (local * parent->world.scale);
                        world.rotate = rotationOf(point->rotation) * parent->world.rotate;
                        world.scale = parent->world.scale * point->scale;
                        return world;
                    }
                }
            }
            auto* node = depth > 0 ? object->IsNode() : nullptr;
            if (!node) {
                return std::nullopt;
            }
            for (const auto& child : node->children) {
                if (auto found = parentPointWorld(child.get(), name, depth - 1)) {
                    return found;
                }
            }
            return std::nullopt;
        }
    }

    std::optional<RE::NiTransform> connectPointWorld(RE::NiAVObject* gun, const std::string_view name)
    {
        if (!gun || !available()) {
            return std::nullopt;
        }
        if (const auto* node = findNamed(gun, name, 12)) {
            return node->world;
        }
        return parentPointWorld(gun, name, 12);
    }

    ChildPoints childConnectPoints(const RE::NiAVObject* root)
    {
        ChildPoints points;
        if (available()) {
            collectChildPoints(root, 3, points);
        }
        return points;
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
