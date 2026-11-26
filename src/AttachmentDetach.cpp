#include "PCH.h"

#include "AttachmentDetach.h"
#include "NativeMods.h"
#include "PartPresentation.h"

#include <ROCK/Client.h>
#include <ROCK/Core.h>
#include <ROCK/Grab.h>
#include <ROCK/Input.h>
#include <ROCK/Weapon.h>
#include <ROCK/WeaponParts.h>
#include <RPS/Runtime/SavedForm.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
        // A held part goes into the inventory within this time, or the attach
        // is abandoned and the part stays where ROCK left it.
        constexpr float kStashWaitSeconds = 3.0f;
        constexpr std::uint32_t kModCollectionFlag = 0x80;
        // The held part's root within this distance of the slot it fits arms
        // the trigger (game units, about 18 cm).
        constexpr float kAttachReach = 14.0f;
        // OpenVR's trigger button.
        constexpr std::uint32_t kTriggerButton = 33;
        // Fallout4.esm's muzzle and scope attach points (ap_gun_Muzzle,
        // ap_gun_Scope): every part that goes into them shows its own model as
        // a loose item. ROCK's classification adds mod-added attach points.
        constexpr std::array<std::uint32_t, 2> kSeedSlots{ 0x0002249C, 0x00022499 };

        // Muzzle devices, optics and rail accessories (lasers, flashlights and
        // their combinations), as ROCK classifies the parts on the gun.
        [[nodiscard]] bool detachableKind(const std::uint32_t kind) noexcept
        {
            switch (static_cast<PartKind>(kind)) {
            case PartKind::MuzzleDevice:
            case PartKind::Scope:
            case PartKind::Sight:
            case PartKind::LaserSight:
            case PartKind::Flashlight:
            case PartKind::LaserFlashlightCombo:
                return true;
            default:
                return false;
            }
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
            // Attach: ROCK puts the held part into the inventory.
            Stashing,
            // The weapon is back on its way to the firing hand and, after a
            // detach, the part to the support hand; each finishes on its own.
            Delivering,
        };

        // One detach or attach, from the press to the weapon back in hand.
        struct Detach
        {
            Step step{ Step::Idle };
            std::uint64_t stashCommand{ 0 };
            float stashWaitSeconds{ 0.0f };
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

        // The part a hand holds, refreshed when the reference or the gun changes.
        struct HeldPart
        {
            std::uint32_t reference{ 0 };
            std::uint64_t weaponGeneration{ 0 };
            api::Hand hand{ api::Hand::None };
            std::uint32_t looseMod{ 0 };
            // The part that goes on the gun in hand; 0 when none fits.
            std::uint32_t mod{ 0 };
            presentation::Label label{};
            // The gun's connect point nodes the part plugs into ("P-Muzzle").
            std::vector<std::string> slotNodes;
            // The part's centre in its model's frame. ROCK centres the loose
            // model on the reference, so this is where the reference's root
            // sits once the part is on the gun: the model's root goes onto the
            // connect point, and many parts are authored in the gun's frame
            // with that point at the gun's origin.
            RE::NiPoint3 centre{};
            bool slotMissingReported{ false };
            bool armed{ false };
        };

        // The trigger of the hand holding a part that fits, while it is armed.
        struct AttachTrigger
        {
            api::Hand hand{ api::Hand::None };
            bool reserved{ false };
            // Released since arming; only a fresh press attaches.
            bool released{ false };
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
            // Every weapon object mod with its own model -> its loose mod, its
            // attach point keyword, and the reverse map.
            std::unordered_map<std::uint32_t, std::uint32_t> looseModOf;
            std::unordered_map<std::uint32_t, std::uint32_t> slotOf;
            std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> modsOfLoose;
            // The catalog's object mods in load order.
            std::vector<std::uint32_t> catalogOrder;
            // Attach points whose parts show their model and can be attached.
            std::unordered_set<std::uint32_t> partSlots;
            // Object mod -> the name of the gun it belongs to ("" when unknown).
            std::unordered_map<std::uint32_t, std::string> weaponNameOf;
            // A folded bipod's object mod -> its deployed one, and back.
            std::unordered_map<std::uint32_t, std::uint32_t> bipodPartner;
            std::unordered_set<std::uint32_t> bipodDeployed;
            // The detachable parts learned from ROCK's classification: one
            // loose item model per loose mod, kept in the co-save so parts in the
            // world show their model from the first frame after a load.
            std::vector<api::weaponparts::LooseItemModel> models;
            std::unordered_map<std::uint32_t, std::size_t> modelIndex;
            bool modelsChanged{ false };
            Lease lease{};
            Detach detach{};
            // The weapon generation whose detachable parts carry our targets.
            std::uint64_t targetedGeneration{ 0 };
            // The last grip whose wait for the lease was logged.
            std::uint64_t blockedGrip{ 0 };
            HeldPart held{};
            AttachTrigger trigger{};
        };

        Runtime s_runtime;

        [[nodiscard]] bool bound() noexcept
        {
            return s_runtime.frameCallback != 0;
        }

        // Bipods. Guns that can fold and deploy a bipod ship it as two object
        // mods of one attach point named alike, one folded and one deployed
        // ("Bipod - Collapsed" / "Bipod - Extended", "[Bipod] Folded" /
        // "[Bipod] Unfolded", "Magpul - Inactive" / "Magpul - Active"); folding
        // swaps one for the other, as the workbench would. Editor IDs are not
        // loaded on VR, so the pair is found from the names and model files.
        enum class Fold : std::uint8_t
        {
            Unknown,
            Folded,
            Deployed,
        };

        // Lower-case words; camel case and letter/digit changes split words.
        [[nodiscard]] std::vector<std::string> wordsOf(const std::string_view text)
        {
            std::vector<std::string> words;
            std::string word;
            const auto flush = [&] {
                if (!word.empty()) {
                    words.push_back(std::move(word));
                    word.clear();
                }
            };
            unsigned char previous = 0;
            for (const char c : text) {
                const auto u = static_cast<unsigned char>(c);
                if (!std::isalnum(u)) {
                    flush();
                    previous = 0;
                    continue;
                }
                if (previous && ((std::islower(previous) && std::isupper(u)) ||
                                    (std::isalpha(previous) != 0) != (std::isalpha(u) != 0))) {
                    flush();
                }
                word.push_back(static_cast<char>(std::tolower(u)));
                previous = u;
            }
            flush();
            return words;
        }

        [[nodiscard]] bool isFoldWord(const std::string& w)
        {
            return w == "folded" || w == "collapsed" || w == "up" || w == "closed" || w == "inactive" || w == "stowed" ||
                w == "fold";
        }

        [[nodiscard]] bool isDeployWord(const std::string& w)
        {
            return w == "unfolded" || w == "down" || w == "open" || w == "opened" || w == "active" || w == "deployed" ||
                w == "uncollapsed" || w == "unfold";
        }

        // "Extended" deploys only on its own; beside another state word it is
        // leg length ("folded Extended").
        [[nodiscard]] bool isLengthWord(const std::string& w) { return w == "extended" || w == "extend" || w == "ex"; }

        [[nodiscard]] Fold foldOf(const std::vector<std::string>& words)
        {
            const bool folded = std::ranges::any_of(words, isFoldWord);
            const bool deployed = std::ranges::any_of(words, isDeployWord);
            if (folded != deployed) {
                return folded ? Fold::Folded : Fold::Deployed;
            }
            return !folded && std::ranges::any_of(words, isLengthWord) ? Fold::Deployed : Fold::Unknown;
        }

        // The words that name the bipod itself, without state words and numbers.
        [[nodiscard]] std::string stemOf(const std::vector<std::string>& words)
        {
            const bool stated = std::ranges::any_of(words, [](const auto& w) { return isFoldWord(w) || isDeployWord(w); });
            std::string stem;
            for (const auto& w : words) {
                const bool digits = std::ranges::all_of(w, [](unsigned char c) { return std::isdigit(c) != 0; });
                if (isFoldWord(w) || isDeployWord(w) || (isLengthWord(w) && !stated) || digits) {
                    continue;
                }
                stem += stem.empty() ? w : " " + w;
            }
            return stem;
        }

        struct BipodCandidate
        {
            std::uint32_t mod{ 0 };
            std::uint32_t slot{ 0 };
            Fold fold{ Fold::Unknown };
            // The state word is in the displayed name, not only the model file.
            bool named{ false };
            std::string nameStem;
            std::string modelStem;
        };

        [[nodiscard]] std::optional<BipodCandidate> bipodCandidate(RE::BGSMod::Attachment::Mod* mod)
        {
            const char* model = static_cast<const RE::TESModel*>(mod)->model.c_str();
            if (!model || !*model) {
                return std::nullopt;
            }
            std::string_view file{ model };
            file = file.substr(file.find_last_of("\\/") == std::string_view::npos ? 0 : file.find_last_of("\\/") + 1);
            file = file.substr(0, file.find_last_of('.'));
            const auto name = RE::TESFullName::GetFullName(*mod, false);
            const auto nameWords = wordsOf(name);
            const auto modelWords = wordsOf(file);
            const auto bipod = [](const std::vector<std::string>& words) {
                return std::ranges::any_of(words, [](const auto& w) { return w.find("bipod") != std::string::npos; });
            };
            if (!bipod(nameWords) && !bipod(modelWords)) {
                return std::nullopt;
            }
            const auto* slot = native_mods::attachPointOf(mod);
            BipodCandidate candidate{};
            candidate.mod = mod->GetFormID();
            candidate.slot = slot ? slot->GetFormID() : 0;
            candidate.fold = foldOf(nameWords);
            candidate.named = candidate.fold != Fold::Unknown;
            if (!candidate.named) {
                candidate.fold = foldOf(modelWords);
            }
            candidate.nameStem = stemOf(nameWords);
            candidate.modelStem = stemOf(modelWords);
            return candidate;
        }

        // Pairs a folded and a deployed bipod of one attach point and stem; one
        // side may carry no state word when the other does ("Bipod (folded)" /
        // "Bipod"). At least one of the two names states it, so a model file
        // alone ("..._OpenedBipod" barrel) never makes a pair.
        void pairBipods(const std::vector<BipodCandidate>& candidates)
        {
            for (const bool byName : { true, false }) {
                std::map<std::pair<std::uint32_t, std::string>, std::vector<const BipodCandidate*>> groups;
                for (const auto& c : candidates) {
                    if (c.slot) {
                        groups[{ c.slot, byName ? c.nameStem : c.modelStem }].push_back(&c);
                    }
                }
                for (const auto& [key, members] : groups) {
                    std::vector<const BipodCandidate*> folded, deployed, unknown;
                    for (const auto* c : members) {
                        (c->fold == Fold::Folded ? folded : c->fold == Fold::Deployed ? deployed : unknown).push_back(c);
                    }
                    const BipodCandidate* f = nullptr;
                    const BipodCandidate* d = nullptr;
                    if (folded.size() == 1 && deployed.size() == 1) {
                        f = folded[0];
                        d = deployed[0];
                    } else if (folded.size() == 1 && deployed.empty() && unknown.size() == 1) {
                        f = folded[0];
                        d = unknown[0];
                    } else if (deployed.size() == 1 && folded.empty() && unknown.size() == 1) {
                        f = unknown[0];
                        d = deployed[0];
                    }
                    if (!f || !d || !(f->named || d->named) || s_runtime.bipodPartner.contains(f->mod) ||
                        s_runtime.bipodPartner.contains(d->mod)) {
                        continue;
                    }
                    s_runtime.bipodPartner.emplace(f->mod, d->mod);
                    s_runtime.bipodPartner.emplace(d->mod, f->mod);
                    s_runtime.bipodDeployed.insert(d->mod);
                }
            }
            spdlog::info("Bipods that fold and deploy: {} pairs of {} bipod parts", s_runtime.bipodDeployed.size(),
                candidates.size());
        }

        // Every weapon object mod with its own model and a loose mod. Which of
        // them detach is ROCK's classification of the part on the gun: keyword
        // editor IDs, which would name attach points, are not loaded on VR.
        void buildCatalog()
        {
            auto* data = RE::TESDataHandler::GetSingleton();
            if (!data || !native_mods::available()) {
                return;
            }
            std::vector<BipodCandidate> bipods;
            for (auto* mod : data->GetFormArray<RE::BGSMod::Attachment::Mod>()) {
                if (!mod || (mod->GetFormFlags() & kModCollectionFlag) != 0 ||
                    mod->targetFormType.get() != RE::ENUM_FORM_ID::kWEAP) {
                    continue;
                }
                if (auto bipod = bipodCandidate(mod)) {
                    bipods.push_back(std::move(*bipod));
                }
                const char* model = static_cast<const RE::TESModel*>(mod)->model.c_str();
                auto* loose = model && *model ? native_mods::looseModOf(mod) : nullptr;
                if (loose && s_runtime.looseModOf.emplace(mod->GetFormID(), loose->GetFormID()).second) {
                    const auto* slot = native_mods::attachPointOf(mod);
                    s_runtime.slotOf.emplace(mod->GetFormID(), slot ? slot->GetFormID() : 0);
                    s_runtime.modsOfLoose[loose->GetFormID()].push_back(mod->GetFormID());
                    s_runtime.catalogOrder.push_back(mod->GetFormID());
                }
            }
            spdlog::info("Weapon parts with a model and a loose mod: {}", s_runtime.looseModOf.size());
            pairBipods(bipods);
        }

        // Sends the learned models to ROCK when they changed. Any thread: ROCK
        // takes them from serialization callbacks too.
        void registerModels() noexcept
        {
            if (!s_runtime.modelsChanged || !s_runtime.parts) {
                return;
            }
            s_runtime.modelsChanged = false;
            const auto status = s_runtime.parts->setLooseItemModels(s_runtime.client.owner(), s_runtime.models.data(),
                static_cast<std::uint32_t>(s_runtime.models.size()));
            if (status != api::Status::Ok) {
                spdlog::error("ROCK refused {} loose item models (status {})", s_runtime.models.size(),
                    static_cast<std::uint32_t>(status));
                return;
            }
            spdlog::info("Registered {} loose item models with ROCK", s_runtime.models.size());
        }

        // A part ROCK classified as detachable: its loose mod shows its model. A
        // loose mod several parts share keeps the part learned first until one
        // of the others is detached (preferModel).
        void learn(const std::uint32_t mod) noexcept
        {
            const auto loose = s_runtime.looseModOf.find(mod);
            if (loose == s_runtime.looseModOf.end() ||
                s_runtime.models.size() >= api::weaponparts::kMaxLooseItemModels ||
                !s_runtime.modelIndex.try_emplace(loose->second, s_runtime.models.size()).second) {
                return;
            }
            api::weaponparts::LooseItemModel entry{};
            entry.baseFormId = loose->second;
            entry.modelFormId = mod;
            s_runtime.models.push_back(entry);
            s_runtime.modelsChanged = true;
        }

        // Every part of the attach point slot shows its model as a loose item
        // (the first of a shared loose mod in load order) and can be attached.
        void learnSlot(const std::uint32_t slot) noexcept
        {
            if (!slot || !s_runtime.partSlots.insert(slot).second) {
                return;
            }
            const auto before = s_runtime.models.size();
            for (const auto mod : s_runtime.catalogOrder) {
                if (s_runtime.slotOf[mod] == slot) {
                    learn(mod);
                }
            }
            spdlog::info("Attach point {:08X}: {} more loose parts show their model", slot,
                s_runtime.models.size() - before);
        }

        // The models of the vanilla muzzle and scope parts, before anything
        // was learned from a gun or the co-save.
        void seedModels() noexcept
        {
            s_runtime.models.clear();
            s_runtime.modelIndex.clear();
            s_runtime.partSlots.clear();
            s_runtime.modelsChanged = true;
            for (const auto slot : kSeedSlots) {
                learnSlot(slot);
            }
        }

        // The loose mod of mod shows mod: a detach, or a part from the co-save.
        void preferModel(const std::uint32_t mod) noexcept
        {
            const auto loose = s_runtime.looseModOf.find(mod);
            if (loose == s_runtime.looseModOf.end()) {
                return;
            }
            learn(mod);
            const auto found = s_runtime.modelIndex.find(loose->second);
            if (found != s_runtime.modelIndex.end() && s_runtime.models[found->second].modelFormId != mod) {
                s_runtime.models[found->second].modelFormId = mod;
                s_runtime.modelsChanged = true;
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

        // mod 0: the equipped stack, whatever it carries.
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
                    if (!mod || std::ranges::binary_search(mods, mod)) {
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

        // After an attach: the unworn copy that carries mod, its other mods
        // from the recorded ones (the write drops the part it replaced and any
        // part that only that one held); the largest such set.
        struct FoundStack
        {
            std::uint32_t index{ 0 };
            std::vector<std::uint32_t> mods;
        };

        [[nodiscard]] std::optional<FoundStack> attachedStack(RE::PlayerCharacter& player, const RE::TESObjectWEAP* weapon,
            const StackIdentity& identity, const std::uint32_t mod)
        {
            const RE::BSAutoReadLock lock{ player.inventoryList->rwLock };
            std::optional<FoundStack> best{};
            for (auto& item : player.inventoryList->data) {
                if (item.object != weapon) {
                    continue;
                }
                std::uint32_t index = 0;
                for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++index) {
                    if (stack->GetCount() <= 0 || stack->IsEquipped()) {
                        continue;
                    }
                    auto mods = modsOf(*stack);
                    if (!std::ranges::binary_search(mods, mod)) {
                        continue;
                    }
                    const bool fromRecorded = std::ranges::all_of(mods,
                        [&](const std::uint32_t m) { return m == mod || std::ranges::binary_search(identity.mods, m); });
                    if (fromRecorded && (!best || mods.size() > best->mods.size())) {
                        best = FoundStack{ index, std::move(mods) };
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
                preferModel(modId);
                registerModels();
                player->AddObjectToContainer(looseMod, nullptr, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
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

        // The press on a bipod that folds: take the weapon out of the firing
        // hand, put the other state's object mod into that exact stack (it
        // replaces this one in the same attach point) and equip it back.
        void beginBipodSwap(const api::weapon::WeaponState& state, const std::uint32_t modId) noexcept
        {
            const auto partner = s_runtime.bipodPartner.find(modId);
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(state.weaponFormId);
            auto* next = partner != s_runtime.bipodPartner.end()
                ? RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(partner->second)
                : nullptr;
            if (!player || !player->inventoryList || !weapon || !next) {
                spdlog::warn("Bipod swap of {:08X} on {:08X} skipped: player, weapon or other state unavailable", modId,
                    state.weaponFormId);
                return;
            }
            const auto identity = equippedStackWith(*player, weapon, modId);
            if (!identity) {
                spdlog::warn("Bipod swap skipped: the equipped {:08X} does not carry {:08X}", state.weaponFormId, modId);
                return;
            }
            releaseLease();
            const auto unequip = s_runtime.weapon->unequipWeapon(s_runtime.client.owner(), 0, state.weaponFormId);
            if (unequip != api::Status::Ok) {
                spdlog::warn("Bipod swap of {:08X} skipped: ROCK refused to unequip {:08X} (status {})", modId,
                    state.weaponFormId, static_cast<std::uint32_t>(unequip));
                return;
            }
            auto& job = s_runtime.detach;
            job = {};
            job.step = Step::Delivering;
            job.firingHand = state.firingHand;
            job.supportHand = state.supportHand;
            job.weapon = state.weaponFormId;
            job.mod = next->GetFormID();
            const auto* stack = unwornStackLike(*player, weapon, *identity);
            if (!stack) {
                job = {};
                spdlog::warn("Bipod swap of {:08X}: the unequipped {:08X} stack was not found; it stays in the inventory",
                    modId, state.weaponFormId);
                return;
            }
            const auto unchangedIndex = stackIndexOf(*player, weapon, stack);
            const bool swapped = native_mods::attachModToStack(player, weapon, stack, next);
            native_mods::notifyStacksChanged(player, weapon);
            const auto changed = swapped ? attachedStack(*player, weapon, *identity, next->GetFormID()) : std::nullopt;
            const auto index = changed ? std::optional<std::uint32_t>(changed->index) : unchangedIndex;
            spdlog::info("Bipod {:08X} -> {:08X} ({}) on {:08X}: swapped={} stackIndex={}", modId, next->GetFormID(),
                s_runtime.bipodDeployed.contains(next->GetFormID()) ? "deploy" : "fold", state.weaponFormId,
                changed.has_value(), index ? static_cast<int>(*index) : -1);
            if (index) {
                requestEquip(job, *index);
            } else {
                job.equipDone = true;
                spdlog::warn("Bipod swap of {:08X}: the {:08X} stack was not found; it stays in the inventory", modId,
                    state.weaponFormId);
            }
        }

        // A part the support hand may grip for the trigger: a detachable part
        // with a loose mod, or a bipod that folds.
        [[nodiscard]] bool triggerPart(const std::uint32_t kind, const std::uint32_t mod)
        {
            return s_runtime.bipodPartner.contains(mod) || (detachableKind(kind) && s_runtime.looseModOf.contains(mod));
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

        [[nodiscard]] std::string lowered(std::string_view text)
        {
            std::string out(text);
            std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        // The gun a part belongs to: the named weapon with all of the part's
        // target keywords that the most weapon forms share (the base gun over
        // a unique variant), then the lowest form ID. Cached per object mod.
        const std::string& weaponNameFor(const std::uint32_t modId)
        {
            auto [entry, inserted] = s_runtime.weaponNameOf.try_emplace(modId);
            if (!inserted) {
                return entry->second;
            }
            auto* mod = RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(modId);
            std::vector<RE::BGSKeyword*> keywords;
            for (const auto index : native_mods::targetKeywordIndices(mod)) {
                if (auto* keyword = native_mods::typedKeyword(native_mods::kModAssociationKeyword, index)) {
                    keywords.push_back(keyword);
                }
            }
            auto* data = RE::TESDataHandler::GetSingleton();
            if (keywords.empty() || !data) {
                return entry->second;
            }
            struct Count
            {
                std::uint32_t forms{ 0 };
                std::uint32_t firstFormId{ 0 };
            };
            std::unordered_map<std::string, Count> counts;
            for (auto* weapon : data->GetFormArray<RE::TESObjectWEAP>()) {
                if (!weapon || !std::ranges::all_of(keywords, [&](auto* k) { return weapon->HasKeyword(k); })) {
                    continue;
                }
                const auto name = RE::TESFullName::GetFullName(*weapon, false);
                if (name.empty()) {
                    continue;
                }
                auto& count = counts[std::string(name)];
                if (count.forms++ == 0) {
                    count.firstFormId = weapon->GetFormID();
                }
            }
            const auto best = std::ranges::max_element(counts, [](const auto& a, const auto& b) {
                return a.second.forms != b.second.forms ? a.second.forms < b.second.forms
                                                        : a.second.firstFormId > b.second.firstFormId;
            });
            if (best != counts.end()) {
                entry->second = best->first;
            }
            return entry->second;
        }

        void releaseAttachTrigger() noexcept
        {
            auto& trigger = s_runtime.trigger;
            if (trigger.reserved) {
                static_cast<void>(s_runtime.input->clearHandInputSuppression(s_runtime.client.owner(), trigger.hand));
            }
            trigger = {};
        }

        // The part the reference is, for the gun in hand: its label, the part
        // that fits (the model the loose mod shows first), and its slot nodes.
        void describeHeldPart(HeldPart& held, RE::TESObjectREFR& reference, const api::weapon::WeaponState& state,
            const bool weaponReady)
        {
            const auto candidates = s_runtime.modsOfLoose.find(held.looseMod);
            std::vector<std::uint32_t> parts;
            if (candidates != s_runtime.modsOfLoose.end()) {
                const auto shown = s_runtime.modelIndex.find(held.looseMod);
                if (shown != s_runtime.modelIndex.end()) {
                    parts.push_back(s_runtime.models[shown->second].modelFormId);
                }
                for (const auto mod : candidates->second) {
                    if (s_runtime.partSlots.contains(s_runtime.slotOf[mod]) && std::ranges::find(parts, mod) == parts.end()) {
                        parts.push_back(mod);
                    }
                }
            }
            if (parts.empty()) {
                return;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(state.weaponFormId);
            if (weaponReady && player && player->inventoryList && weapon) {
                const RE::BSAutoReadLock lock{ player->inventoryList->rwLock };
                for (auto& item : player->inventoryList->data) {
                    if (item.object != weapon) {
                        continue;
                    }
                    for (auto* stack = item.stackData.get(); stack && !held.mod; stack = stack->nextStack.get()) {
                        if (!stack->IsEquipped()) {
                            continue;
                        }
                        for (const auto mod : parts) {
                            if (native_mods::modFits(RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(mod), weapon,
                                    stack->extra.get())) {
                                held.mod = mod;
                                break;
                            }
                        }
                    }
                    break;
                }
            }
            auto* loose = RE::TESForm::GetFormByID(held.looseMod);
            held.label.part = loose ? std::string(RE::TESFullName::GetFullName(*loose, false)) : std::string{};
            held.label.weapon = held.mod && weapon ? std::string(RE::TESFullName::GetFullName(*weapon, false))
                                                   : weaponNameFor(parts.front());
            if (!held.label.weapon.empty() &&
                lowered(held.label.part).find(lowered(held.label.weapon)) != std::string::npos) {
                held.label.weapon.clear();
            }
            auto* root3D = reference.Get3D();
            const auto points = native_mods::childConnectPoints(root3D);
            for (const auto& point : points.names) {
                if (point.size() > 2 && point.starts_with("C-")) {
                    held.slotNodes.push_back("P-" + point.substr(2));
                }
            }
            if (points.modelRoot && root3D && points.modelRoot->world.scale > 1.0e-4f) {
                const auto& model = points.modelRoot->world;
                // World to local is the stored rotation itself; local to world
                // its transpose (ROCK's TransformMath).
                held.centre = model.rotate * (root3D->world.translate - model.translate) * (1.0f / model.scale);
            }
            std::string slots;
            for (const auto& name : held.slotNodes) {
                slots += (slots.empty() ? "" : ",") + name;
            }
            spdlog::info("Holding {:08X} ({}, loose mod {:08X}) in the {} hand: {} on {:08X}, slots {}", held.reference,
                held.label.part, held.looseMod, handName(held.hand),
                held.mod ? fmt::format("part {:08X} fits", held.mod) : std::string("no part fits"), state.weaponFormId,
                slots.empty() ? std::string("none") : slots);
        }

        // The press on a held part: ROCK puts it into the inventory first, so
        // the engine attaches a part the player owns and nothing is duplicated.
        void beginAttach(const api::weapon::WeaponState& state, const api::core::Snapshot& snapshot) noexcept
        {
            const auto& held = s_runtime.held;
            api::grab::HeldInventoryStashRequest request{};
            request.hand = held.hand;
            request.targetFormId = held.reference;
            request.worldGeneration = snapshot.sample.worldGeneration;
            request.skeletonGeneration = snapshot.sample.skeletonGeneration;
            request.providerGeneration = snapshot.sample.providerGeneration;
            auto& job = s_runtime.detach;
            job = {};
            const auto status = s_runtime.grab->requestHeldInventoryStash(s_runtime.client.owner(), &request, &job.stashCommand);
            if (status != api::Status::Ok && status != api::Status::RequestQueued) {
                job = {};
                spdlog::warn("ROCK refused to stash {:08X} for the attach (status {}); it stays in the hand",
                    held.reference, static_cast<std::uint32_t>(status));
                return;
            }
            job.step = Step::Stashing;
            job.firingHand = state.firingHand;
            job.supportHand = held.hand;
            job.weapon = state.weaponFormId;
            job.mod = held.mod;
            job.looseMod = held.looseMod;
            spdlog::info("Attach {:08X} (loose mod {:08X}) to {:08X}: stashing {:08X} from the {} hand", held.mod,
                held.looseMod, state.weaponFormId, held.reference, handName(held.hand));
            releaseAttachTrigger();
            presentation::hide();
            s_runtime.held = {};
        }

        // The part is in the inventory: take the weapon out of the firing hand,
        // attach the part to that exact stack, return the parts it replaced,
        // and equip the weapon back into the same hand.
        void finishAttach() noexcept
        {
            auto& job = s_runtime.detach;
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(job.weapon);
            auto* mod = RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(job.mod);
            auto* loose = RE::TESForm::GetFormByID<RE::TESObjectMISC>(job.looseMod);
            if (!player || !player->inventoryList || !weapon || !mod || !loose || player->GetInventoryObjectCount(loose) == 0) {
                spdlog::warn("Attach of {:08X} skipped: the part did not reach the inventory", job.mod);
                job = {};
                return;
            }
            const auto identity = equippedStackWith(*player, weapon, 0);
            if (!identity) {
                spdlog::warn("Attach of {:08X} skipped: {:08X} is no longer equipped; the part stays in the inventory",
                    job.mod, job.weapon);
                job = {};
                return;
            }
            const auto unequip = s_runtime.weapon->unequipWeapon(s_runtime.client.owner(), 0, job.weapon);
            if (unequip != api::Status::Ok) {
                spdlog::warn("Attach of {:08X} skipped: ROCK refused to unequip {:08X} (status {}); the part stays in "
                             "the inventory",
                    job.mod, job.weapon, static_cast<std::uint32_t>(unequip));
                job = {};
                return;
            }
            const auto* stack = unwornStackLike(*player, weapon, *identity);
            if (!stack) {
                spdlog::warn("Attach of {:08X}: the unequipped {:08X} stack was not found; both stay in the inventory",
                    job.mod, job.weapon);
                job = {};
                return;
            }
            const auto unchangedIndex = stackIndexOf(*player, weapon, stack);
            const bool attached = native_mods::attachModToStack(player, weapon, stack, mod);
            native_mods::notifyStacksChanged(player, weapon);
            const auto changed = attached ? attachedStack(*player, weapon, *identity, job.mod) : std::nullopt;
            std::uint32_t returned = 0;
            if (changed) {
                RE::TESObjectREFR::RemoveItemData removal(loose, 1);
                static_cast<void>(player->RemoveItem(removal));
                // The workbench gives back the loose mod of every part it took off.
                for (const auto old : identity->mods) {
                    if (std::ranges::binary_search(changed->mods, old)) {
                        continue;
                    }
                    const auto oldLoose = s_runtime.looseModOf.find(old);
                    auto* oldMod = RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(old);
                    auto* oldItem = oldLoose != s_runtime.looseModOf.end()
                        ? RE::TESForm::GetFormByID<RE::TESObjectMISC>(oldLoose->second)
                        : native_mods::looseModOf(oldMod);
                    if (oldItem) {
                        player->AddObjectToContainer(oldItem, nullptr, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
                        ++returned;
                    }
                }
            }
            const auto index = changed ? std::optional<std::uint32_t>(changed->index) : unchangedIndex;
            spdlog::info("Attach {:08X} ({} mods) to {:08X}: attached={} found={} returned {} parts, stackIndex={}", job.mod,
                identity->mods.size(), job.weapon, attached, changed.has_value(), returned,
                index ? static_cast<int>(*index) : -1);
            job.step = Step::Delivering;
            if (index) {
                requestEquip(job, *index);
            } else {
                job.equipDone = true;
                spdlog::warn("Attach of {:08X}: the {:08X} stack was not found; it stays in the inventory", job.mod,
                    job.weapon);
            }
        }

        void pollStash(const api::core::Snapshot& snapshot) noexcept
        {
            auto& job = s_runtime.detach;
            if (std::isfinite(snapshot.deltaSeconds) && snapshot.deltaSeconds > 0.0f) {
                job.stashWaitSeconds += snapshot.deltaSeconds;
            }
            api::grab::InteractionCommandResult result{};
            const auto status = s_runtime.grab->getInteractionCommandResult(s_runtime.client.owner(), job.stashCommand, &result);
            using State = api::grab::InteractionCommandState;
            if (status == api::Status::Ok && result.state == State::Queued && job.stashWaitSeconds < kStashWaitSeconds) {
                return;
            }
            if (status == api::Status::Ok && result.state == State::Succeeded) {
                finishAttach();
                return;
            }
            spdlog::warn("Stash of loose mod {:08X} for the attach ended: status {} state {} failure {}; nothing attached",
                job.looseMod, static_cast<std::uint32_t>(status), static_cast<std::uint32_t>(result.state),
                static_cast<std::uint32_t>(result.failure));
            job = {};
        }

        // A hand holding a detachable part: the label follows it; when it
        // fits the gun in the other hand, the slot is marked and, with the part
        // at the slot, that hand's trigger attaches it.
        void watchHeldPart(const api::core::Snapshot& snapshot) noexcept
        {
            const auto owner = s_runtime.client.owner();
            api::weapon::WeaponState state{};
            using Flag = api::weapon::WeaponStateFlag;
            constexpr auto ready = static_cast<std::uint32_t>(Flag::Valid) |
                static_cast<std::uint32_t>(Flag::WeaponEquipped) | static_cast<std::uint32_t>(Flag::WeaponPresent) |
                static_cast<std::uint32_t>(Flag::WeaponDrawn) |
                static_cast<std::uint32_t>(Flag::HandPoseHandoffComplete);
            constexpr auto pending =
                static_cast<std::uint32_t>(Flag::IdentityPending) | static_cast<std::uint32_t>(Flag::DrawPending);
            const bool weaponReady = s_runtime.weapon->getWeaponState(owner, 0, &state) == api::Status::Ok &&
                (state.flags & ready) == ready && (state.flags & pending) == 0 && state.firingHand != api::Hand::None;

            // The hand opposite the firing hand first; with no gun, either hand.
            const auto other = state.firingHand == api::Hand::Left ? api::Hand::Right : api::Hand::Left;
            api::grab::HeldObjectPose pose{};
            api::Hand heldHand = api::Hand::None;
            RE::TESObjectREFR* reference = nullptr;
            for (const auto hand : { other, other == api::Hand::Left ? api::Hand::Right : api::Hand::Left }) {
                if (hand == state.firingHand && weaponReady) {
                    continue;
                }
                api::grab::HeldObjectPose candidate{};
                if (s_runtime.grab->getHeldObjectPose(owner, hand, &candidate) != api::Status::Ok ||
                    !candidate.referenceFormId) {
                    continue;
                }
                auto* ref = RE::TESForm::GetFormByID<RE::TESObjectREFR>(candidate.referenceFormId);
                const auto* base = ref ? ref->GetObjectReference() : nullptr;
                if (base && s_runtime.modsOfLoose.contains(base->GetFormID())) {
                    pose = candidate;
                    heldHand = hand;
                    reference = ref;
                    break;
                }
            }
            auto& held = s_runtime.held;
            if (!reference) {
                if (held.reference) {
                    presentation::hide();
                    held = {};
                }
                releaseAttachTrigger();
                return;
            }
            const auto generation = weaponReady ? state.weaponGenerationKey : 0;
            if (held.reference != pose.referenceFormId || held.weaponGeneration != generation || held.hand != heldHand) {
                held = {};
                held.reference = pose.referenceFormId;
                held.weaponGeneration = generation;
                held.hand = heldHand;
                held.looseMod = reference->GetObjectReference()->GetFormID();
                describeHeldPart(held, *reference, state, weaponReady);
                releaseAttachTrigger();
            }
            if (held.label.part.empty()) {
                presentation::hide();
                releaseAttachTrigger();
                return;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            const auto* hmd = player ? player->vrNodes.hmdNode : nullptr;
            held.label.anchor = { pose.rootWorld.translate[0], pose.rootWorld.translate[1], pose.rootWorld.translate[2] };
            if (hmd) {
                held.label.viewer = { hmd->world.translate.x, hmd->world.translate.y, hmd->world.translate.z };
            }
            std::optional<presentation::Point> slot{};
            if (held.mod && weaponReady && player && player->vrNodes.equippedWeaponNode) {
                for (const auto& name : held.slotNodes) {
                    if (const auto point = native_mods::connectPointWorld(player->vrNodes.equippedWeaponNode, name)) {
                        const auto target = point->translate + point->rotate.Transpose() * (held.centre * point->scale);
                        slot = presentation::Point{ target.x, target.y, target.z };
                        break;
                    }
                }
                if (!slot && !held.slotMissingReported) {
                    held.slotMissingReported = true;
                    spdlog::info("Part {:08X} fits {:08X} but none of its slot nodes is on the gun", held.mod,
                        state.weaponFormId);
                }
            }
            presentation::show(held.label, slot);

            const auto dx = slot ? slot->x - held.label.anchor.x : 0.0f;
            const auto dy = slot ? slot->y - held.label.anchor.y : 0.0f;
            const auto dz = slot ? slot->z - held.label.anchor.z : 0.0f;
            const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            const bool armed = slot && distance <= kAttachReach;
            if (armed != held.armed) {
                held.armed = armed;
                spdlog::info("Attach trigger for part {:08X} {} ({:.1f} units from its slot)", held.mod,
                    armed ? "armed" : "disarmed", distance);
            }
            auto& trigger = s_runtime.trigger;
            if (!armed || trigger.hand != held.hand) {
                releaseAttachTrigger();
            }
            if (!armed) {
                return;
            }
            // While armed, the trigger is this addon's: a held trigger reaches
            // neither the game nor ROCK.
            api::input::HandInputSuppressionRequest suppression{};
            suppression.hand = held.hand;
            suppression.flags = static_cast<std::uint32_t>(api::input::HandInputSuppressionFlag::ReserveButtonChord);
            suppression.leaseFrames = 2;
            suppression.chordButtons[held.hand == api::Hand::Left ? 0 : 1] = 1ull << kTriggerButton;
            trigger.hand = held.hand;
            trigger.reserved = s_runtime.input->setHandInputSuppression(owner, &suppression) == api::Status::Ok;
            api::input::RawWandButtonState button{};
            if (s_runtime.input->getRawWandButtonState(owner, held.hand, kTriggerButton, &button) != api::Status::Ok ||
                !button.available) {
                return;
            }
            if (!button.held) {
                trigger.released = true;
            } else if (trigger.released) {
                beginAttach(state, snapshot);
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
                const bool bipod = s_runtime.bipodPartner.contains(detail.omodFormId);
                if (detail.weaponGenerationKey != generation || (!detachableKind(detail.partKind) && !bipod)) {
                    continue;
                }
                // The part's source node when ROCK names one, otherwise its
                // collider (a generated sight has no source node).
                const bool bySource = detail.sourceKey != 0;
                const auto sameTarget = [&](const api::weaponparts::Target& t) {
                    return bySource ? t.sourceKey == detail.sourceKey : t.bodyId == detail.bodyId;
                };
                const char* skipped = !bipod && !s_runtime.looseModOf.contains(detail.omodFormId) ? "no loose mod or model"
                    : !bySource && detail.bodyId == api::weaponparts::kNoBody ? "no source or collider"
                    : std::ranges::any_of(targets, sameTarget)                ? "already targeted"
                    : targets.size() == api::weaponparts::kMaxTargets         ? "target table full"
                                                                              : nullptr;
                const auto& b = detail.localBoundsGame;
                spdlog::info("  part '{}' kind {} mod {:08X} body {} bounds ({:.1f},{:.1f},{:.1f})-({:.1f},{:.1f},{:.1f}): {}{}",
                    detail.sourceName, detail.partKind, detail.omodFormId, detail.bodyId, b.min.x, b.min.y, b.min.z,
                    b.max.x, b.max.y, b.max.z, skipped ? skipped : "target", bipod ? " (bipod that folds)" : "");
                if (s_runtime.looseModOf.contains(detail.omodFormId)) {
                    learn(detail.omodFormId);
                    learnSlot(s_runtime.slotOf[detail.omodFormId]);
                }
                if (skipped) {
                    continue;
                }
                api::weaponparts::Target target{};
                target.flags = static_cast<std::uint32_t>(bySource ? api::weaponparts::TargetFlag::MatchSourceKey
                                                                   : api::weaponparts::TargetFlag::MatchBodyId) |
                    static_cast<std::uint32_t>(api::weaponparts::TargetFlag::NonExclusive);
                target.grabMode = api::weaponparts::GrabMode::AttachOnly;
                target.weaponGenerationKey = generation;
                target.sourceKey = detail.sourceKey;
                target.bodyId = bySource ? api::weaponparts::kNoBody : detail.bodyId;
                target.groupId = 1;
                targets.push_back(target);
            }
            const auto status = targets.empty()
                ? s_runtime.parts->clearPartTargets(owner, 0)
                : s_runtime.parts->setPartTargets(owner, 0, targets.data(), static_cast<std::uint32_t>(targets.size()));
            spdlog::info("Weapon {:08X} generation {:016X}: {} detachable part targets of {} colliders (status {})",
                state.weaponFormId, generation, targets.size(), count, static_cast<std::uint32_t>(status));
            registerModels();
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
            // The weapon is in the hand and settled. ROCK's equip transition may
            // stay active for seconds after that; an unequip it cannot take now
            // is refused (Busy) and the part stays on the gun.
            using Flag = api::weapon::WeaponStateFlag;
            constexpr auto ready = static_cast<std::uint32_t>(Flag::Valid) |
                static_cast<std::uint32_t>(Flag::WeaponEquipped) | static_cast<std::uint32_t>(Flag::WeaponPresent) |
                static_cast<std::uint32_t>(Flag::WeaponDrawn) |
                static_cast<std::uint32_t>(Flag::HandPoseHandoffComplete);
            constexpr auto pending =
                static_cast<std::uint32_t>(Flag::IdentityPending) | static_cast<std::uint32_t>(Flag::DrawPending);
            const bool supported = s_runtime.weapon->getWeaponState(owner, 0, &state) == api::Status::Ok &&
                (state.flags & ready) == ready && (state.flags & pending) == 0 &&
                state.supportHand != api::Hand::None && state.firingHand != api::Hand::None &&
                s_runtime.parts->getGripState(owner, state.supportHand, &grip) == api::Status::Ok && grip.active &&
                grip.weaponSlot == 0 && triggerPart(grip.partKind, grip.omodFormId);
            auto& lease = s_runtime.lease;
            if (!supported) {
                // A grip on a detachable part that cannot lease yet: say once why.
                if (state.firingHand != api::Hand::None && !grip.active) {
                    static_cast<void>(s_runtime.parts->getGripState(owner,
                        state.firingHand == api::Hand::Left ? api::Hand::Right : api::Hand::Left, &grip));
                }
                if (grip.active && triggerPart(grip.partKind, grip.omodFormId) && grip.gripSequence != s_runtime.blockedGrip) {
                    s_runtime.blockedGrip = grip.gripSequence;
                    spdlog::info("Grip on part {:08X} waits: weapon flags {:#x} support hand {} firing hand {}",
                        grip.omodFormId, state.flags, static_cast<std::uint32_t>(state.supportHand),
                        static_cast<std::uint32_t>(state.firingHand));
                }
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
                if (s_runtime.bipodPartner.contains(grip.omodFormId)) {
                    beginBipodSwap(state, grip.omodFormId);
                } else {
                    beginDetach(state, grip.omodFormId);
                }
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
                    releaseAttachTrigger();
                    presentation::hide();
                    s_runtime.held = {};
                    return;
                }
                if (s_runtime.detach.step == Step::Stashing) {
                    pollStash(*snapshot);
                }
                pollDetach(*snapshot);
                maintainTargets();
                if (s_runtime.detach.step == Step::Idle) {
                    watchSupportGrip(*snapshot);
                    watchHeldPart(*snapshot);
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
                reportBindFailure("ROCK refused the binding", status);
                return;
            }
            spdlog::info("Bound ROCK Core 2.0, Grab 2.2, Input 2.1, Weapon 2.0 and WeaponParts 2.1");
            s_runtime.modelsChanged = true;
        }

        // Co-save record PART version 2: a count, then each learned part's
        // object mod as a saved form (plugin and local ID; its loose mod comes
        // from the current load order). Version 1 held raw form IDs, resolved
        // through F4SE.
        constexpr std::uint32_t kSaveId = 'RADT';
        constexpr std::uint32_t kPartsRecord = 'PART';
        constexpr std::uint32_t kPartsVersion = 2;
        constexpr std::uint32_t kPartsVersionRawIds = 1;
        // Parts dropped on a load are named one by one up to this many.
        constexpr std::uint32_t kDroppedLogLines = 8;
        namespace saved_forms = RPS::Runtime::SavedForms;
        using SavedFormDirectory = saved_forms::EngineFormDirectory<RE::TESDataHandler, RE::TESForm>;

        void F4SEAPI onSave(const F4SE::SerializationInterface* serialization)
        {
            auto* handler = RE::TESDataHandler::GetSingleton();
            if (!handler) {
                spdlog::error("Co-save write of the learned parts failed: no data handler");
                return;
            }
            const SavedFormDirectory directory{ *handler };
            std::vector<saved_forms::SavedForm> parts;
            parts.reserve(s_runtime.models.size());
            for (const auto& model : s_runtime.models) {
                if (auto part = saved_forms::save(model.modelFormId, directory)) {
                    parts.push_back(std::move(*part));
                } else {
                    spdlog::warn("Learned part {:08X} names no loaded plugin; not saved", model.modelFormId);
                }
            }
            const auto count = static_cast<std::uint32_t>(parts.size());
            if (!serialization->OpenRecord(kPartsRecord, kPartsVersion) || !serialization->WriteRecordData(count)) {
                spdlog::error("Co-save write of the learned parts failed");
                return;
            }
            const auto write = [&](const void* data, const std::uint32_t bytes) { return serialization->WriteRecordData(data, bytes); };
            for (const auto& part : parts) {
                if (!saved_forms::write(part, write)) {
                    spdlog::error("Co-save write of the learned parts failed");
                    return;
                }
            }
            spdlog::info("Saved {} learned parts (version {})", count, kPartsVersion);
        }

        void F4SEAPI onRevert(const F4SE::SerializationInterface*)
        {
            seedModels();
        }

        void F4SEAPI onLoad(const F4SE::SerializationInterface* serialization)
        {
            std::uint32_t type = 0, version = 0, length = 0;
            while (serialization->GetNextRecordInfo(type, version, length)) {
                if (type != kPartsRecord || (version != kPartsVersion && version != kPartsVersionRawIds)) {
                    continue;
                }
                const auto learn = [](const std::uint32_t mod) {
                    preferModel(mod);
                    learnSlot(s_runtime.slotOf[mod]);
                };
                if (version == kPartsVersion) {
                    auto* handler = RE::TESDataHandler::GetSingleton();
                    std::uint32_t remaining = length;
                    std::uint32_t count = 0;
                    if (!handler || remaining < sizeof(count) || serialization->ReadRecordData(count) != sizeof(count)) {
                        spdlog::error("Co-save record of the learned parts is unreadable");
                        continue;
                    }
                    remaining -= sizeof(count);
                    const SavedFormDirectory directory{ *handler };
                    const auto read = [&](void* data, const std::uint32_t bytes) { return serialization->ReadRecordData(data, bytes); };
                    std::uint32_t dropped = 0;
                    for (std::uint32_t i = 0; i < count; ++i) {
                        const auto part = saved_forms::read(read, remaining);
                        if (!part) {
                            spdlog::error("Co-save record of the learned parts cut short at {} of {}", i, count);
                            break;
                        }
                        if (const auto resolved = saved_forms::resolve(*part, directory)) {
                            learn(resolved.formID);
                        } else if (dropped++ < kDroppedLogLines) {
                            spdlog::info("Learned part {} {:06X} dropped: {}", part->file, part->id,
                                saved_forms::statusName(resolved.status));
                        }
                    }
                    continue;
                }
                std::uint32_t count = 0;
                serialization->ReadRecordData(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    std::uint32_t mod = 0;
                    if (serialization->ReadRecordData(mod) != sizeof(mod)) {
                        break;
                    }
                    if (const auto resolved = serialization->ResolveFormID(mod)) {
                        learn(*resolved);
                    }
                }
            }
            // Before the loaded cells show their references.
            registerModels();
            spdlog::info("Restored {} learned parts from the co-save", s_runtime.models.size());
        }
    }

    void start() noexcept
    {
        try {
            if (!native_mods::available()) {
                return;
            }
            if (s_runtime.looseModOf.empty()) {
                buildCatalog();
                seedModels();
            }
            bindRock();
            registerModels();
        } catch (...) {
            spdlog::error("Attachment detach start failed");
        }
    }

    bool installSerialization() noexcept
    {
        const auto* serialization = F4SE::GetSerializationInterface();
        if (!serialization) {
            return false;
        }
        serialization->SetUniqueID(kSaveId);
        serialization->SetSaveCallback(onSave);
        serialization->SetLoadCallback(onLoad);
        serialization->SetRevertCallback(onRevert);
        return true;
    }

    void reset() noexcept
    {
        s_runtime.detach = {};
        s_runtime.lease = {};
        s_runtime.held = {};
        s_runtime.trigger = {};
        s_runtime.targetedGeneration = 0;
        presentation::hide();
    }
}
