#include "PCH.h"
#include "AttachmentDetach.h"
#include <ShlObj.h>
#include <spdlog/sinks/basic_file_sink.h>

namespace
{
    void initializeLog()
    {
        wchar_t documents[MAX_PATH]{};
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_MYDOCUMENTS, nullptr, SHGFP_TYPE_CURRENT, documents))) {
            throw std::runtime_error("Documents folder is unavailable");
        }
        const auto directory = std::filesystem::path(documents) / L"My Games" / L"Fallout4VR" / L"F4SE";
        std::filesystem::create_directories(directory);
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((directory / L"ROCK_Attachment_Detach.log").string(), true);
        auto logger = std::make_shared<spdlog::logger>("ROCK_Attachment_Detach", std::move(sink));
        logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
        logger->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(logger));
    }

    void F4SEAPI onMessage(F4SE::MessagingInterface::Message* message) noexcept
    {
        if (!message) {
            return;
        }
        try {
            switch (message->type) {
            case F4SE::MessagingInterface::kGameDataReady:
                rock_attachment_detach::start();
                break;
            case F4SE::MessagingInterface::kPreLoadGame:
                rock_attachment_detach::reset();
                break;
            case F4SE::MessagingInterface::kPostLoadGame:
            case F4SE::MessagingInterface::kNewGame:
                rock_attachment_detach::reset();
                rock_attachment_detach::start();
                break;
            default:
                break;
            }
        } catch (const std::exception& error) {
            spdlog::error("Message handling failed: {}", error.what());
        } catch (...) {
            spdlog::error("Message handling failed: unknown exception");
        }
    }
}

// Query rejects the editor and anything but Fallout4VR.exe 1.2.72.0 (the module version, never
// QueryInterface::RuntimeVersion(), which reports F4SEVR's flat-compatibility value).
extern "C" __declspec(dllexport) bool F4SEAPI F4SEPlugin_Query(
    const F4SE::QueryInterface* query, F4SE::PluginInfo* info) noexcept
{
    try {
        if (!query || !info) {
            return false;
        }
        initializeLog();
        info->infoVersion = F4SE::PluginInfo::kVersion;
        info->name = "ROCK_Attachment_Detach";
        info->version = 1;
        if (query->IsEditor() || !REL::Module::IsVR() ||
            REL::Module::get().version() != F4SE::RUNTIME_VR_1_2_72) {
            spdlog::error("Fallout4VR.exe 1.2.72.0 is required");
            return false;
        }
        spdlog::info("Query complete");
        return true;
    } catch (...) {
        return false;
    }
}

extern "C" __declspec(dllexport) bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* load) noexcept
{
    try {
        if (!load) {
            return false;
        }
        F4SE::Init(load, false);
        const auto* messaging = F4SE::GetMessagingInterface();
        if (!rock_attachment_detach::installSerialization()) {
            spdlog::error("F4SE serialization unavailable; learned parts are not kept across loads");
        }
        if (!messaging || !messaging->RegisterListener(onMessage)) {
            spdlog::error("F4SE message registration failed");
            return false;
        }
        spdlog::info("Load complete");
        return true;
    } catch (...) {
        return false;
    }
}
