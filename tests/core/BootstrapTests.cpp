#include "TestSupport.hpp"
#include "engine/FFmpegBootstrap.hpp"
#include "engine/JobStore.hpp"

#include <fstream>

MONOSECT_TEST(cancelled_bootstrap_never_downloads_or_creates_files) {
    const auto directory = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    std::stop_source stop;
    stop.request_stop();
    CHECK(!vsm::ensureFFmpeg(directory, {}, stop.get_token()));
    CHECK(!std::filesystem::exists(directory));
}

MONOSECT_TEST(bootstrap_creates_a_missing_tools_folder_and_cleans_up_on_cancel) {
    const auto root = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    const auto directory = root / "media tools";
    std::stop_source stop;
    bool started = false;
    CHECK(!vsm::ensureFFmpeg(directory, [&](const std::string& line) {
        started = line.starts_with("Downloading");
        stop.request_stop();
    }, stop.get_token()));
    CHECK(started);
    CHECK(std::filesystem::is_directory(directory) && std::filesystem::is_empty(directory));
    std::filesystem::remove_all(root);
}

MONOSECT_TEST(bootstrap_preserves_existing_tools_and_unrelated_downloads_on_cancel) {
    const auto directory = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    std::filesystem::create_directories(directory / "ffmpeg_extract_tmp");
    std::ofstream(directory / "ffmpeg.exe") << "old";
    std::ofstream(directory / "ffmpeg_download.zip") << "other";
    std::stop_source stop;
    CHECK(!vsm::ensureFFmpeg(directory, [&](const std::string& line) {
        if (line.starts_with("Downloading")) {
            stop.request_stop();
        }
    }, stop.get_token()));
    CHECK(stop.stop_requested());
    CHECK_EQ(3u, std::filesystem::file_size(directory / "ffmpeg.exe"));
    CHECK_EQ(5u, std::filesystem::file_size(directory / "ffmpeg_download.zip"));
    CHECK(std::filesystem::is_directory(directory / "ffmpeg_extract_tmp"));
    std::filesystem::remove_all(directory);
}

MONOSECT_TEST(bootstrap_rejects_a_file_in_place_of_the_tools_folder_before_download) {
    const auto file = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    std::ofstream(file) << "keep";
    std::string status;
    CHECK(!vsm::ensureFFmpeg(file, [&](const std::string& line) { status = line; }));
    CHECK(status.find("folder") != std::string::npos);
    CHECK_EQ(4u, std::filesystem::file_size(file));
    std::filesystem::remove(file);
}
