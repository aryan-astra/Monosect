// MonoSect — the job database: append-only, metadata only, robust to damage.
#include "TestSupport.hpp"

#include "engine/JobStore.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

using namespace monosect::core;
using namespace monosect::test;

namespace {

std::filesystem::path temporaryDatabase(const char* name) {
    return std::filesystem::temp_directory_path() / (makeJobId() + "-" + name);
}

JobRecord makeRecord(const std::string& id, const std::string& state, int parts) {
    JobRecord record;
    record.jobId = id;
    record.startedAt = "2026-01-01T00:00:00";
    record.finishedAt = "2026-01-01T00:00:10";
    record.finalState = state;
    record.message = "test";
    record.sourcePath = "C:\\media\\a file.mp4";
    record.sourceBytes = 1234567;
    record.sourceDuration = Rational{10, 1};
    record.outputDirectory = "C:\\out";
    record.constraintDescription = "at most 2.00 GiB";
    for (int i = 1; i <= parts; ++i) {
        SegmentOutcome part;
        part.index = i;
        part.path = "C:\\out\\part " + std::to_string(i) + ".mp4";
        part.fileSizeBytes = 1000 * i;
        part.duration = Rational{2, 1};
        part.verified = true;
        part.committed = true;
        record.parts.push_back(part);
    }
    return record;
}

} // namespace

MONOSECT_TEST(records_round_trip_and_stay_metadata_only) {
    const std::filesystem::path path = temporaryDatabase("monosect-jobs-1.jsonl");
    JobStore store(path);
    CHECK(store.append(makeRecord("job-a", "completed", 3)).ok());
    CHECK(store.append(makeRecord("job-b", "failed", 0)).ok());

    auto loaded = store.loadRecent(10);
    CHECK(loaded.has_value());
    CHECK_EQ(2u, loaded.value().size());
    CHECK_EQ(std::string("job-b"), loaded.value().front().jobId);   // newest first
    CHECK_EQ(std::string("completed"), loaded.value().back().finalState);
    CHECK_EQ(3u, loaded.value().back().parts.size());
    CHECK_EQ(ByteCount{3000}, loaded.value().back().parts.back().fileSizeBytes);

    // The file must contain no media bytes: it is a text log, one object per line.
    std::string contents;
    {
        std::ifstream stream(path, std::ios::binary);
        contents.assign((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    }   // the handle is closed before the delete below, which Windows requires
    CHECK(contents.find("job-a") != std::string::npos);
    CHECK(contents.find("\\x00") == std::string::npos);
    std::filesystem::remove(path);
}

MONOSECT_TEST(a_damaged_line_is_reported_not_hidden) {
    const std::filesystem::path path = temporaryDatabase("monosect-jobs-2.jsonl");
    {
        JobStore store(path);
        CHECK(store.append(makeRecord("good", "completed", 1)).ok());
    }
    {
        std::ofstream append(path, std::ios::app);
        append << "{ this is not json\n";
    }
    {
        JobStore store(path);
        CHECK(store.append(makeRecord("also-good", "completed", 1)).ok());
        auto loaded = store.loadRecent(10);
        CHECK(loaded.has_value());
        CHECK_EQ(2u, loaded.value().size());
        CHECK_EQ(1, store.damagedRecordCount());
    }
    std::filesystem::remove(path);
}

MONOSECT_TEST(history_stops_after_the_requested_valid_jobs_and_resets_damage_each_read) {
    const auto path = temporaryDatabase("history.jsonl");
    const JobStore store(path);
    {
        std::ofstream out(path, std::ios::binary);
        out << "{\"job_id\":\"repeat\",\"message\":\"original\"}\n";
        for (int i = 0; i < 5000; ++i) {
            out << "{\"job_id\":\"old-" << i << "\"}\n";
        }
        out << "damaged older line\n"
               "{\"job_id\":\"repeat\",\"message\":\"newest\"}\r\n"
               "\r\n \t\r\n{bad}\n[]\n"
               "{\"job_id\":\"last\"}\n";
    }

    const auto recent = store.loadRecent(2);
    CHECK(recent.has_value());
    CHECK_EQ(2u, recent.value().size());
    CHECK_EQ("last", recent.value().front().jobId);
    CHECK_EQ("newest", recent.value().back().message);
    CHECK_EQ(2, store.damagedRecordCount());

    const auto duplicate = store.find("repeat");
    CHECK(duplicate.has_value());
    CHECK_EQ("newest", duplicate.value().message);
    CHECK_EQ(2, store.damagedRecordCount());
    CHECK(store.find("last").has_value());
    CHECK_EQ(0, store.damagedRecordCount());

    const auto missing = store.find("missing");
    CHECK(!missing.has_value());
    CHECK(missing.error().code == ErrorCode::JobNotFound);
    CHECK_EQ(3, store.damagedRecordCount());

    const auto all = store.loadRecent(0);
    CHECK(all.has_value());
    CHECK_EQ(5003u, all.value().size());
    CHECK_EQ("original", all.value().back().message);
    CHECK_EQ(3, store.damagedRecordCount());
    std::filesystem::remove(path);
}

MONOSECT_TEST(history_reads_long_plans_across_blocks_and_accepts_an_unterminated_final_record) {
    const auto path = temporaryDatabase("long-history.jsonl");
    const JobStore store(path);
    auto first = makeRecord("first", "completed", 1);
    first.planJson = std::string(70000, 'a') + "\n\"middle\"\\end" + std::string(80000, 'b');
    auto last = makeRecord("last", "completed", 0);
    // Put the boundary immediately before a record, between two scan blocks.
    last.message = std::string(64 * 1024 - last.toJson().size() + last.message.size(), 'c');
    {
        std::ofstream out(path, std::ios::binary);
        out << first.toJson() << "\r\n" << last.toJson();
    }
    const auto loaded = store.loadRecent(-1);
    CHECK(loaded.has_value());
    CHECK_EQ(2u, loaded.value().size());
    CHECK(loaded.value().front().message == last.message);
    CHECK(loaded.value().back().planJson == first.planJson);
    CHECK_EQ(0, store.damagedRecordCount());
    const auto found = store.find("first");
    CHECK(found.has_value());
    CHECK(found.value().planJson == first.planJson);
    std::filesystem::remove(path);
}

MONOSECT_TEST(appending_after_missing_newlines_preserves_existing_bytes_and_new_jobs) {
    const auto path = temporaryDatabase("interrupted-history.jsonl");
    const JobStore store(path);
    const auto first = makeRecord("first", "completed", 0);
    const auto second = makeRecord("second", "completed", 1);
    const auto last = makeRecord("last", "completed", 0);
    const std::string partial = "{\"job_id\":\"unfinished\",\"plan\":\"" + std::string(180000, 'x');
    std::ofstream(path, std::ios::binary) << first.toJson();
    CHECK(store.append(second).ok());
    std::ofstream(path, std::ios::binary | std::ios::app) << partial;
    CHECK(store.append(last).ok());
    const auto loaded = store.loadRecent();
    CHECK(loaded.has_value());
    CHECK_EQ(3u, loaded.value().size());
    CHECK_EQ("last", loaded.value().front().jobId);
    CHECK_EQ("first", loaded.value().back().jobId);
    CHECK_EQ(1, store.damagedRecordCount());
    {
        std::ifstream in(path, std::ios::binary);
        const std::string contents{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        CHECK(contents == first.toJson() + "\n" + second.toJson() + "\n" + partial + "\n" + last.toJson() + "\n");
    }
    std::filesystem::remove(path);
}

MONOSECT_TEST(missing_and_empty_histories_are_distinct_from_a_non_file_path) {
    const auto path = temporaryDatabase("empty-history.jsonl");
    const JobStore store(path);
    const auto missing = store.loadRecent();
    CHECK(missing.has_value());
    CHECK(missing.value().empty());
    CHECK(!std::filesystem::exists(path));
    std::ofstream(path, std::ios::binary).close();
    const auto empty = store.loadRecent();
    CHECK(empty.has_value());
    CHECK(empty.value().empty());
    std::filesystem::remove(path);

    const JobStore directory(path.parent_path());
    const auto unreadable = directory.loadRecent();
    CHECK(!unreadable.has_value());
    CHECK(unreadable.error().code == ErrorCode::DatabaseError);
    const auto lookup = directory.find("anything");
    CHECK(!lookup.has_value());
    CHECK(lookup.error().code == ErrorCode::DatabaseError);
}

MONOSECT_TEST(an_unwritable_database_reports_an_error_instead_of_crashing) {
    const auto blocker = temporaryDatabase("monosect-blocker");
    std::ofstream(blocker).put('x');
    JobStore store(blocker / "jobs.jsonl");
    const Status status = store.append(makeRecord("x", "completed", 1));
    CHECK(!status.ok());
    CHECK(!status.error.message.empty());
    std::filesystem::remove(blocker);
}

#if defined(_WIN32)
MONOSECT_TEST(default_history_preserves_unicode_profile_paths) {
    const auto root = std::filesystem::temp_directory_path() / makeJobId() /
                      std::filesystem::path(L"\u65e5\u672c\u8a9e");
    const wchar_t* previous = ::_wgetenv(L"LOCALAPPDATA");
    const std::wstring saved = previous != nullptr ? previous : L"";
    CHECK_EQ(0, ::_wputenv_s(L"LOCALAPPDATA", root.c_str()));
    const auto store = JobStore::defaultStore();
    CHECK_EQ(0, ::_wputenv_s(L"LOCALAPPDATA", saved.c_str()));
    CHECK(store.path() == root / "MonoSect" / "jobs.jsonl");
    CHECK(store.append(makeRecord("unicode-profile", "completed", 1)).ok());
    const auto loaded = store.loadRecent(1);
    CHECK(loaded.has_value());
    CHECK_EQ(1u, loaded.value().size());
    std::error_code error;
    std::filesystem::remove_all(root.parent_path(), error);
    CHECK(!error);
}
#endif
