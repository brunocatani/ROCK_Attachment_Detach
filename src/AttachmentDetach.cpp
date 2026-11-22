#include "PCH.h"

#include "AttachmentDetach.h"
#include "NativeMods.h"

#include <ROCK/Client.h>
#include <ROCK/Core.h>
#include <ROCK/Grab.h>
#include <ROCK/Input.h>
#include <ROCK/Weapon.h>
#include <ROCK/WeaponParts.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rock_attachment_detach
{
    namespace
    {
        namespace api = rock::api;
        using PartKind = api::weaponparts::PartKind;

        // A detached part reaches the support hand within this time, or stays
        // in the inventory.
        constexpr float kGrabWaitSeconds = 3.0f;
        constexpr std::uint32_t kModCollectionFlag = 0x80;

        // The detachable slots, by the attach point's editor ID: muzzle devices
        // and scopes or sights. A "...Display" attach point is the workbench
        // display node, never a part.
        [[nodiscard]] bool containsAny(std::string_view text, std::initializer_list<std::string_view> words) noexcept
        {
            const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
            for (const auto word : words) {
                const auto found = std::search(text.begin(), text.end(), word.begin(), word.end(),
                    [&](char a, char b) { return lower(a) == b; });
                if (found != text.end()) {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool detachableAttachPoint(const RE::BGSMod::Attachment::Mod& mod) noexcept
        {
            const auto* keyword =
                RE::BGSKeyword::GetTypedKeywordByIndex(RE::KeywordType::kAttachPoint, mod.attachPoint.keywordIndex);
            const char* name = keyword ? keyword->formEditorID.c_str() : nullptr;
            if (!name || !*name) {
                return false;
            }
            const std::string_view id{ name };
            return !containsAny(id, { "display" }) &&
                containsAny(id, { "muzzle", "suppress", "silenc", "compensat", "brake", "scope", "sight", "optic",
                                    "reflex", "holo" });
        }

        [[nodiscard]] bool detachableKind(const std::uint32_t kind) noexcept
        {
            return kind == static_cast<std::uint32_t>(PartKind::MuzzleDevice) ||
                kind == static_cast<std::uint32_t>(PartKind::Scope) || kind == static_cast<std::uint32_t>(PartKind::Sight);
        }

        [[nodiscard]] constexpr const char* handName(const api::Hand hand) noexcept
        {
            return hand == api::Hand::Left ? "left" : "right";
        }

        // The object mods a stack carries, by form ID.
        [[nodiscard]] std::vector<std::uint32_t> modsOf(const RE::BGSInventoryItem::Stack& stack)
        {
            std::vector<std::uint32_t> mods;
            const auto* extra = stack.extra ? stack.extra->GetByType<RE::BGSObjectInstanceExtra>() : nullptr;
            if (extra) {
                for (const auto& entry : extra->GetIndexData()) {
                    mods.push_back(entry.objectID);
                }
            }
            std::ranges::sort(mods);
            return mods;
        }

        [[nodiscard]] std::uint16_t uniqueIdOf(const RE::BGSInventoryItem::Stack& stack) noexcept
        {
            const auto* tag = stack.extra ? stack.extra->GetByType<RE::ExtraUniqueID>() : nullptr;
            return tag ? tag->uniqueID : 0;
        }

        enum class Step : std::uint8_t
        {
            Idle,
            // The weapon is back on its way to the firing hand and the part to
            // the support hand; each finishes on its own.
            Delivering,
        };

        struct Detach
        {
            Step step{ Step::Idle };
            api::Hand firingHand{ api::Hand::None };
            api::Hand supportHand{ api::Hand::None };
            std::uint32_t weapon{ 0 };
            std::uint32_t mod{ 0 };
            std::uint32_t looseMod{ 0 };
            std::uint64_t equipCommand{ 0 };
            bool equipDone{ true };
            std::uint64_t grabCommand{ 0 };
            bool grabPending{ false };
            bool grabDone{ true };
            float grabWaitSeconds{ 0.0f };
        };

        // The support grip the trigger lease belongs to.
        struct Lease
        {
            bool held{ false };
            api::Hand hand{ api::Hand::None };
            std::uint64_t gripSequence{ 0 };
            std::uint32_t mod{ 0 };
            std::optional<std::uint64_t> baseline{};
            bool conflictReported{ false };
        };

        struct Runtime
        {
            api::Client client;
            const api::core::Api* core{};
            const api::grab::Api* grab{};
            const api::input::Api* input{};
            const api::weapon::Api* weapon{};
            const api::weaponparts::Api* parts{};
            std::uint64_t frameCallback{ 0 };
            bool bindFailureReported{ false };
            bool modelsRegistered{ false };
            // Detachable object mod -> its loose mod.
            std::unordered_map<std::uint32_t, std::uint32_t> looseModOf;
            // The loose item models ROCK shows, one per loose mod.
            std::vector<api::weaponparts::LooseItemModel> models;
            std::unordered_map<std::uint32_t, std::size_t> modelIndex;
            Lease lease{};
            Detach detach{};
            // The weapon generation whose detachable parts carry our targets.
            std::uint64_t targetedGeneration{ 0 };
        };

        Runtime s_runtime;

        [[nodiscard]] bool bound() noexcept
        {
            return s_runtime.frameCallback != 0;
        }

        // Every muzzle and scope object mod with its own model and a loose mod.
        // A loose mod several such mods share shows the first; a detach of
        // another one makes that one its model (see showModelOf).
        void buildCatalog()
        {
            auto* data = RE::TESDataHandler::GetSingleton();
            if (!data || !native_mods::available()) {
                return;
            }
            std::size_t scanned = 0;
            for (auto* mod : data->GetFormArray<RE::BGSMod::Attachment::Mod>()) {
                if (!mod || (mod->GetFormFlags() & kModCollectionFlag) != 0 ||
                    mod->targetFormType.get() != RE::ENUM_FORM_ID::kWEAP) {
                    continue;
                }
                ++scanned;
                const char* model = static_cast<const RE::TESModel*>(mod)->model.c_str();
                if (!model || !*model || !detachableAttachPoint(*mod)) {
                    continue;
                }
                auto* loose = native_mods::looseModOf(mod);
                if (!loose) {
                    continue;
                }
                s_runtime.looseModOf.emplace(mod->GetFormID(), loose->GetFormID());
                if (s_runtime.modelIndex.try_emplace(loose->GetFormID(), s_runtime.models.size()).second) {
                    api::weaponparts::LooseItemModel entry{};
                    entry.baseFormId = loose->GetFormID();
                    entry.modelFormId = mod->GetFormID();
                    s_runtime.models.push_back(entry);
                }
            }
            spdlog::info("Detachable parts: {} of {} weapon object mods, {} loose mods", s_runtime.looseModOf.size(),
                scanned, s_runtime.models.size());
        }

        void registerModels() noexcept
        {
            if (s_runtime.modelsRegistered || !bound()) {
                return;
            }
            if (s_runtime.models.empty()) {
                buildCatalog();
            }
            if (s_runtime.models.size() > api::weaponparts::kMaxLooseItemModels) {
                spdlog::warn("{} loose mods exceed ROCK's {} loose item models; the rest show their own model",
                    s_runtime.models.size(), api::weaponparts::kMaxLooseItemModels);
                s_runtime.models.resize(api::weaponparts::kMaxLooseItemModels);
            }
            const auto status = s_runtime.parts->setLooseItemModels(s_runtime.client.owner(), s_runtime.models.data(),
                static_cast<std::uint32_t>(s_runtime.models.size()));
            if (status != api::Status::Ok) {
                spdlog::error("ROCK refused the loose item models (status {})", static_cast<std::uint32_t>(status));
                return;
            }
            s_runtime.modelsRegistered = true;
            spdlog::info("Registered {} loose item models with ROCK", s_runtime.models.size());
        }

        // A loose mod shared by several parts shows the part just detached.
        void showModelOf(const std::uint32_t looseMod, const std::uint32_t mod) noexcept
        {
            const auto found = s_runtime.modelIndex.find(looseMod);
            if (found == s_runtime.modelIndex.end() || s_runtime.models[found->second].modelFormId == mod) {
                return;
            }
            const auto previous = s_runtime.models[found->second].modelFormId;
            s_runtime.models[found->second].modelFormId = mod;
            const auto status = s_runtime.parts->setLooseItemModels(s_runtime.client.owner(), s_runtime.models.data(),
                static_cast<std::uint32_t>(s_runtime.models.size()));
            if (status != api::Status::Ok) {
                s_runtime.models[found->second].modelFormId = previous;
                spdlog::warn("ROCK refused the model change of loose mod {:08X} (status {})", looseMod,
                    static_cast<std::uint32_t>(status));
            }
        }

        // ROCK's own equip and grab would accept the hand.
        [[nodiscard]] bool handFree(const api::Hand hand) noexcept
        {
            api::grab::HandInteractionState state{};
            if (s_runtime.grab->getHandInteractionState(s_runtime.client.owner(), hand, &state) != api::Status::Ok) {
                return false;
            }
            using Flag = api::grab::HandInteractionFlag;
            using Phase = api::grab::HandInteractionPhase;
            constexpr auto bit = [](const Flag flag) { return static_cast<std::uint32_t>(flag); };
            constexpr auto busy = bit(Flag::LooseObject) | bit(Flag::LooseWeapon) | bit(Flag::FiringGrip) |
                bit(Flag::PartGrip) | bit(Flag::PartCarry) | bit(Flag::NativeWeaponCarry) | bit(Flag::RockGripActive) |
                bit(Flag::TouchGrab) | bit(Flag::FixedSurfaceLatch) | bit(Flag::GlobalSurfaceLatch) |
                bit(Flag::TransitionSuppressed);
            return (state.flags & bit(Flag::Valid)) != 0 && (state.flags & busy) == 0 && state.heldBodyCount == 0 &&
                (state.phase == Phase::Idle || state.phase == Phase::Touching || state.phase == Phase::Selecting);
        }

        void releaseLease() noexcept
        {
            if (s_runtime.lease.held) {
                static_cast<void>(s_runtime.input->clearSupportTrigger(s_runtime.client.owner()));
            }
            s_runtime.lease = {};
        }

        // The player's equipped stack of weapon that carries mod: its mods and
        // ExtraUniqueID.
        struct StackIdentity
        {
            std::vector<std::uint32_t> mods;
            std::uint16_t uniqueId{ 0 };
        };

        [[nodiscard]] std::optional<StackIdentity> equippedStackWith(RE::PlayerCharacter& player,
            const RE::TESObjectWEAP* weapon, const std::uint32_t mod)
        {
            const RE::BSAutoReadLock lock{ player.inventoryList->rwLock };
            for (auto& item : player.inventoryList->data) {
                if (item.object != weapon) {
                    continue;
                }
                for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
                    if (!stack->IsEquipped()) {
                        continue;
                    }
                    auto mods = modsOf(*stack);
                    if (std::ranges::binary_search(mods, mod)) {
                        return StackIdentity{ std::move(mods), uniqueIdOf(*stack) };
                    }
                }
            }
            return std::nullopt;
        }

        // After the unequip: the unworn stack with exactly the recorded mods and
        // tag (identical copies are interchangeable).
        [[nodiscard]] const RE::BGSInventoryItem::Stack* unwornStackLike(RE::PlayerCharacter& player,
            const RE::TESObjectWEAP* weapon, const StackIdentity& identity)
        {
            const RE::BSAutoReadLock lock{ player.inventoryList->rwLock };
            for (auto& item : player.inventoryList->data) {
                if (item.object != weapon) {
                    continue;
                }
                for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
                    if (stack->GetCount() > 0 && !stack->IsEquipped() && uniqueIdOf(*stack) == identity.uniqueId &&
                        modsOf(*stack) == identity.mods) {
                        return stack;
                    }
                }
            }
            return nullptr;
        }

        // The stack index of the copy the write changed: unworn, without mod,
        // its mods a subset of the recorded ones (the write also drops a child
        // part whose slot came from mod); the largest such set.
        [[nodiscard]] std::optional<std::uint32_t> modifiedStackIndex(RE::PlayerCharacter& player,
            const RE::TESObjectWEAP* weapon, const StackIdentity& identity, const std::uint32_t mod)
        {
            const RE::BSAutoReadLock lock{ player.inventoryList->rwLock };
            std::optional<std::uint32_t> best{};
            std::size_t bestSize = 0;
            for (auto& item : player.inventoryList->data) {
                if (item.object != weapon) {
                    continue;
                }
                std::uint32_t index = 0;
                for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++index) {
                    if (stack->GetCount() <= 0 || stack->IsEquipped()) {
                        continue;
                    }
                    const auto mods = modsOf(*stack);
                    if (std::ranges::binary_search(mods, mod) || !std::ranges::includes(identity.mods, mods)) {
                        continue;
                    }
                    if (!best || mods.size() > bestSize) {
                        best = index;
                        bestSize = mods.size();
                    }
                }
                break;
            }
            return best;
        }

        [[nodiscard]] std::optional<std::uint32_t> stackIndexOf(RE::PlayerCharacter& player,
            const RE::TESObjectWEAP* weapon, const RE::BGSInventoryItem::Stack* target)
        {
            const RE::BSAutoReadLock lock{ player.inventoryList->rwLock };
            for (auto& item : player.inventoryList->data) {
                if (item.object != weapon) {
                    continue;
                }
                std::uint32_t index = 0;
                for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++index) {
                    if (stack == target) {
                        return index;
                    }
                }
            }
            return std::nullopt;
        }

        void requestEquip(Detach& detach, const std::uint32_t stackIndex) noexcept
        {
            const auto owner = s_runtime.client.owner();
            api::weapon::EquipRequest request{};
            request.hand = detach.firingHand;
            auto status = s_runtime.weapon->captureInventoryWeapon(owner, detach.weapon, stackIndex, &request.item);
            if (status == api::Status::Ok) {
                status = s_runtime.weapon->requestInventoryEquip(owner, &request, &detach.equipCommand);
            }
            detach.equipDone = status != api::Status::RequestQueued && status != api::Status::Ok;
            if (detach.equipDone) {
                spdlog::warn("ROCK refused to re-equip {:08X} (stack {}) into the {} hand (status {}); it stays in the "
                             "inventory",
                    detach.weapon, stackIndex, handName(detach.firingHand), static_cast<std::uint32_t>(status));
            }
        }

        // The press: take the weapon out of the firing hand, remove the part
        // from that exact stack, give its loose mod, equip the weapon back into
        // the same hand and send the loose mod to the support hand.
        void beginDetach(const api::weapon::WeaponState& state, const std::uint32_t modId) noexcept
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(state.weaponFormId);
            auto* mod = RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(modId);
            auto* looseMod = RE::TESForm::GetFormByID<RE::TESObjectMISC>(s_runtime.looseModOf[modId]);
            if (!player || !player->inventoryList || !weapon || !mod || !looseMod) {
                spdlog::warn("Detach of {:08X} from {:08X} skipped: player, weapon, part or loose mod unavailable",
                    modId, state.weaponFormId);
                return;
            }
            const auto identity = equippedStackWith(*player, weapon, modId);
            if (!identity) {
                spdlog::warn("Detach of {:08X} skipped: the equipped {:08X} does not carry it", modId,
                    state.weaponFormId);
                return;
            }
            const auto owner = s_runtime.client.owner();
            releaseLease();
            const auto unequip = s_runtime.weapon->unequipWeapon(owner, 0, state.weaponFormId);
            if (unequip != api::Status::Ok) {
                spdlog::warn("Detach of {:08X} skipped: ROCK refused to unequip {:08X} (status {})", modId,
                    state.weaponFormId, static_cast<std::uint32_t>(unequip));
                return;
            }
            auto& detach = s_runtime.detach;
            detach = {};
            detach.step = Step::Delivering;
            detach.firingHand = state.firingHand;
            detach.supportHand = state.supportHand;
            detach.weapon = state.weaponFormId;
            detach.mod = modId;
            detach.looseMod = looseMod->GetFormID();

            const auto* stack = unwornStackLike(*player, weapon, *identity);
            if (!stack) {
                detach = {};
                spdlog::warn("Detach of {:08X}: the unequipped {:08X} stack was not found; it stays in the inventory",
                    modId, state.weaponFormId);
                return;
            }
            const auto unchangedIndex = stackIndexOf(*player, weapon, stack);
            const bool removed = native_mods::removeModFromStack(player, weapon, stack, mod);
            native_mods::notifyStacksChanged(player, weapon);
            // A failed write leaves the stack as it was: the weapon goes back unchanged.
            const auto index = removed ? modifiedStackIndex(*player, weapon, *identity, modId) : unchangedIndex;
            spdlog::info("Detach {:08X} ({} mods) from {:08X}: firing {} support {} removed={} stackIndex={}", modId,
                identity->mods.size(), state.weaponFormId, handName(state.firingHand), handName(state.supportHand),
                removed, index ? static_cast<int>(*index) : -1);
            if (removed) {
                player->AddObjectToContainer(looseMod, nullptr, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
                showModelOf(detach.looseMod, modId);
                detach.grabPending = true;
                detach.grabDone = false;
            }
            if (index) {
                requestEquip(detach, *index);
            } else {
                spdlog::warn("Detach of {:08X}: the changed {:08X} stack was not found; it stays in the inventory",
                    modId, state.weaponFormId);
            }
        }

        void pollDetach(const api::core::Snapshot& snapshot) noexcept
        {
            auto& detach = s_runtime.detach;
            if (detach.step != Step::Delivering) {
                return;
            }
            const auto owner = s_runtime.client.owner();
            if (!detach.equipDone) {
                api::weapon::EquipResult result{};
                const auto status = s_runtime.weapon->getInventoryEquipResult(owner, detach.equipCommand, &result);
                using State = api::weapon::EquipState;
                if (status != api::Status::Ok || (result.state != State::Queued && result.state != State::Switching)) {
                    detach.equipDone = true;
                    spdlog::info("Re-equip of {:08X} into the {} hand: status {} state {} failure {}", detach.weapon,
                        handName(detach.firingHand), static_cast<std::uint32_t>(status),
                        static_cast<std::uint32_t>(result.state), static_cast<std::uint32_t>(result.failure));
                }
            }
            if (detach.grabPending) {
                if (std::isfinite(snapshot.deltaSeconds) && snapshot.deltaSeconds > 0.0f) {
                    detach.grabWaitSeconds += snapshot.deltaSeconds;
                }
                if (handFree(detach.supportHand)) {
                    api::grab::InventoryItemGrabRequest request{};
                    request.hand = detach.supportHand;
                    request.baseFormId = detach.looseMod;
                    request.worldGeneration = snapshot.sample.worldGeneration;
                    request.skeletonGeneration = snapshot.sample.skeletonGeneration;
                    request.providerGeneration = snapshot.sample.providerGeneration;
                    const auto status = s_runtime.grab->requestInventoryItemGrab(owner, &request, &detach.grabCommand);
                    detach.grabPending = false;
                    detach.grabDone = status != api::Status::RequestQueued && status != api::Status::Ok;
                    spdlog::info("Loose mod {:08X} to the {} hand after {:.2f} s: status {}", detach.looseMod,
                        handName(detach.supportHand), detach.grabWaitSeconds, static_cast<std::uint32_t>(status));
                } else if (detach.grabWaitSeconds >= kGrabWaitSeconds) {
                    detach.grabPending = false;
                    detach.grabDone = true;
                    spdlog::info("The {} hand did not come free; loose mod {:08X} stays in the inventory",
                        handName(detach.supportHand), detach.looseMod);
                }
            } else if (!detach.grabDone) {
                api::grab::InteractionCommandResult result{};
                const auto status = s_runtime.grab->getInteractionCommandResult(owner, detach.grabCommand, &result);
                if (status != api::Status::Ok || result.state != api::grab::InteractionCommandState::Queued) {
                    detach.grabDone = true;
                    spdlog::info("Loose mod {:08X} grab: status {} state {} failure {} reference {:08X}",
                        detach.looseMod, static_cast<std::uint32_t>(status), static_cast<std::uint32_t>(result.state),
                        static_cast<std::uint32_t>(result.failure), result.targetFormId);
                }
            }
            if (detach.equipDone && detach.grabDone && !detach.grabPending) {
                detach = {};
            }
        }

        // The detachable parts of the slot-0 weapon become AttachOnly targets of
        // this owner: the support hand may hold them even where ROCK otherwise
        // allows only authored support grips, the grip does not steer the
        // weapon, and ROCK names this owner as the grip's target owner, which
        // other mods leasing the support trigger yield to. NonExclusive leaves
        // every other part to ROCK's normal grips. Re-registered per weapon
        // generation (the colliders the evidence names).
        void maintainTargets() noexcept
        {
            const auto owner = s_runtime.client.owner();
            api::weapon::WeaponState state{};
            const auto generation =
                s_runtime.weapon->getWeaponState(owner, 0, &state) == api::Status::Ok ? state.weaponGenerationKey : 0;
            if (generation == s_runtime.targetedGeneration) {
                return;
            }
            s_runtime.targetedGeneration = generation;
            if (!generation) {
                static_cast<void>(s_runtime.parts->clearPartTargets(owner, 0));
                return;
            }
            std::array<api::weaponparts::EvidenceDetail, api::weaponparts::kMaxEvidenceDetails> details{};
            std::uint32_t count = 0;
            if (s_runtime.parts->copyEvidenceDetails(owner, 0, details.data(),
                    static_cast<std::uint32_t>(details.size()), &count) != api::Status::Ok) {
                s_runtime.targetedGeneration = 0;
                return;
            }
            std::vector<api::weaponparts::Target> targets;
            for (std::uint32_t i = 0; i < (std::min)(count, static_cast<std::uint32_t>(details.size())); ++i) {
                const auto& detail = details[i];
                if (detail.weaponGenerationKey != generation || !detachableKind(detail.partKind) ||
                    !s_runtime.looseModOf.contains(detail.omodFormId) || !detail.sourceKey ||
                    std::ranges::any_of(targets, [&](const auto& t) { return t.sourceKey == detail.sourceKey; }) ||
                    targets.size() == api::weaponparts::kMaxTargets) {
                    continue;
                }
                api::weaponparts::Target target{};
                target.flags = static_cast<std::uint32_t>(api::weaponparts::TargetFlag::MatchSourceKey) |
                    static_cast<std::uint32_t>(api::weaponparts::TargetFlag::NonExclusive);
                target.grabMode = api::weaponparts::GrabMode::AttachOnly;
                target.weaponGenerationKey = generation;
                target.sourceKey = detail.sourceKey;
                target.groupId = 1;
                targets.push_back(target);
            }
            const auto status = targets.empty()
                ? s_runtime.parts->clearPartTargets(owner, 0)
                : s_runtime.parts->setPartTargets(owner, 0, targets.data(), static_cast<std::uint32_t>(targets.size()));
            spdlog::info("Weapon {:08X} generation {:016X}: {} detachable part targets of {} colliders (status {})",
                state.weaponFormId, generation, targets.size(), count, static_cast<std::uint32_t>(status));
            if (status != api::Status::Ok) {
                s_runtime.targetedGeneration = 0;
            }
        }

        // While the support hand grips a detachable part of the slot-0 weapon,
        // hold that hand's trigger; a new press detaches the part.
        void watchSupportGrip(const api::core::Snapshot& snapshot) noexcept
        {
            const auto owner = s_runtime.client.owner();
            api::weapon::WeaponState state{};
            api::weaponparts::GripState grip{};
            constexpr auto equipped = static_cast<std::uint32_t>(api::weapon::WeaponStateFlag::Valid) |
                static_cast<std::uint32_t>(api::weapon::WeaponStateFlag::WeaponEquipped);
            const bool supported = s_runtime.weapon->getWeaponState(owner, 0, &state) == api::Status::Ok &&
                (state.flags & equipped) == equipped &&
                (state.flags & static_cast<std::uint32_t>(api::weapon::WeaponStateFlag::TransitionActive)) == 0 &&
                state.supportHand != api::Hand::None && state.firingHand != api::Hand::None &&
                s_runtime.parts->getGripState(owner, state.supportHand, &grip) == api::Status::Ok && grip.active &&
                grip.weaponSlot == 0 && detachableKind(grip.partKind) && s_runtime.looseModOf.contains(grip.omodFormId);
            auto& lease = s_runtime.lease;
            if (!supported) {
                releaseLease();
                return;
            }
            if (lease.hand != state.supportHand || lease.gripSequence != grip.gripSequence || lease.mod != grip.omodFormId) {
                releaseLease();
                lease.hand = state.supportHand;
                lease.gripSequence = grip.gripSequence;
                lease.mod = grip.omodFormId;
            }
            api::input::SupportTriggerRequest request{};
            request.weaponSlot = 0;
            request.weaponFormId = state.weaponFormId;
            request.sample = snapshot.sample;
            request.hand = state.supportHand;
            request.leaseFrames = 2;
            auto status = s_runtime.weapon->getInteractionKey(owner, 0, &request.weaponGenerationKey);
            if (status == api::Status::Ok) {
                status = s_runtime.input->setSupportTrigger(owner, &request);
            }
            api::input::SupportTriggerState trigger{};
            if (status == api::Status::Ok) {
                status = s_runtime.input->getSupportTrigger(owner, &trigger);
            }
            if (status != api::Status::Ok || !trigger.active || trigger.owner != owner || trigger.hand != state.supportHand) {
                if (!lease.conflictReported) {
                    lease.conflictReported = true;
                    spdlog::info("Support trigger for {:08X} on {:08X} unavailable (status {}); no detach on this grip",
                        grip.omodFormId, state.weaponFormId, static_cast<std::uint32_t>(status));
                }
                lease.held = false;
                return;
            }
            lease.held = true;
            if (!lease.baseline) {
                lease.baseline = trigger.pressSequence;
                spdlog::info("Holding the {} trigger over part {:08X} (kind {}) of {:08X}", handName(state.supportHand),
                    grip.omodFormId, grip.partKind, state.weaponFormId);
                return;
            }
            if (trigger.pressSequence != *lease.baseline) {
                beginDetach(state, grip.omodFormId);
            }
        }

        void ROCK_CALL onRockFrame(const api::core::Snapshot* snapshot, void*)
        {
            try {
                if (!snapshot || !bound()) {
                    return;
                }
                if (!snapshot->providerReady || !snapshot->frikSkeletonReady || snapshot->menuBlocking ||
                    snapshot->configBlocking) {
                    releaseLease();
                    return;
                }
                pollDetach(*snapshot);
                maintainTargets();
                if (s_runtime.detach.step == Step::Idle) {
                    watchSupportGrip(*snapshot);
                }
            } catch (...) {
                spdlog::error("Attachment detach frame failed");
            }
        }

        void reportBindFailure(const char* what, const api::Status status) noexcept
        {
            if (s_runtime.bindFailureReported) {
                return;
            }
            s_runtime.bindFailureReported = true;
            spdlog::error("Attachment Detach stays off: {} (status {}). It needs ROCK with Grab 2.2, Input 2.1, "
                          "Weapon 2.0 and WeaponParts 2.1.",
                what, static_cast<std::uint32_t>(status));
        }

        void bindRock() noexcept
        {
            if (bound()) {
                return;
            }
            const auto module = ::GetModuleHandleW(L"ROCK.dll");
            if (!module) {
                reportBindFailure("ROCK.dll is not loaded", api::Status::NotReady);
                return;
            }
            const auto query = reinterpret_cast<api::QueryInterfaceV1>(::GetProcAddress(module, api::kQueryExportName));
            if (!query) {
                reportBindFailure("ROCK.dll has no provider API export", api::Status::UnknownInterface);
                return;
            }
            auto status =
                s_runtime.client.owner() ? api::Status::Ok : s_runtime.client.connect(query, "ROCK_Attachment_Detach");
            constexpr auto bits = [](auto... values) { return (static_cast<std::uint32_t>(values) | ...); };
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(bits(api::core::Permission::Read, api::core::Permission::Callbacks),
                    s_runtime.core);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(bits(api::grab::Permission::Read, api::grab::Permission::Write),
                    s_runtime.grab);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(bits(api::input::Permission::Read, api::input::Permission::Write),
                    s_runtime.input);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(bits(api::weapon::Permission::Read, api::weapon::Permission::Write),
                    s_runtime.weapon);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(
                    bits(api::weaponparts::Permission::Read, api::weaponparts::Permission::Write), s_runtime.parts);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.core->registerFrameCallback(s_runtime.client.owner(), &onRockFrame, nullptr,
                    &s_runtime.frameCallback);
            }
            if (status != api::Status::Ok) {
                s_runtime.frameCallback = 0;
                static_cast<void>(s_runtime.client.close());
                s_runtime.core = nullptr;
                s_runtime.grab = nullptr;
                s_runtime.input = nullptr;
                s_runtime.weapon = nullptr;
                s_runtime.parts = nullptr;
                s_runtime.modelsRegistered = false;
                reportBindFailure("ROCK refused the binding", status);
                return;
            }
            spdlog::info("Bound ROCK Core 2.0, Grab 2.2, Input 2.1, Weapon 2.0 and WeaponParts 2.1");
        }
    }

    void start() noexcept
    {
        try {
            if (!native_mods::available()) {
                return;
            }
            bindRock();
            registerModels();
        } catch (...) {
            spdlog::error("Attachment detach start failed");
        }
    }

    void reset() noexcept
    {
        s_runtime.detach = {};
        s_runtime.lease = {};
        s_runtime.targetedGeneration = 0;
    }
}
