// MonoSect — planning: hard limits first, closeness second (TODO 071-093).
#include "TestSupport.hpp"
#include "Fixtures.hpp"

#include "core/SplitPlanner.hpp"
#include "core/SizeModel.hpp"

#include <limits>

using namespace monosect::core;
using namespace monosect::test;

namespace {

SplitPlan planFor(const SyntheticSource& source, const UserConstraint& constraint) {
    SizeModel sizeModel;
    sizeModel.seedFromSource(source.model.formatNames, source.model.fileSize,
                             source.index.totalPayloadBytes());
    NamingPolicy naming;
    SplitPlanner planner(source.model, source.index, constraint, naming, sizeModel);
    auto plan = planner.plan("out");
    CHECK(plan.has_value());
    return plan.has_value() ? plan.value() : SplitPlan{};
}

} // namespace

MONOSECT_TEST(a_size_limit_is_never_predicted_to_be_exceeded) {
    const SyntheticSource source = makeSyntheticSource();
    UserConstraint constraint;
    // One GOP of this fixture is about 136 KiB of payload, so 200 KiB is a limit
    // the source can meet with keyframe-aligned parts.
    constraint.size = SizeLimit{.maxBytes = 200000, .minBytes = std::nullopt};
    constraint.preservation = PreservationMode::KeyframeAligned;
    const SplitPlan plan = planFor(source, constraint);
    CHECK(plan.planned);
    CHECK(plan.segments.size() >= 2);
    for (const SegmentPlan& segment : plan.segments) {
        CHECK(segment.predictedFileBytes <= constraint.size->maxBytes);
        CHECK(segment.endSeconds > segment.startSeconds);
    }
    // Parts are contiguous and cover the source.
    for (std::size_t i = 1; i < plan.segments.size(); ++i) {
        CHECK_EQ(plan.segments[i - 1].endSeconds, plan.segments[i].startSeconds);
    }
    if (!plan.segments.empty()) {
        CHECK(plan.segments.front().startSeconds.isZero());
        CHECK(plan.segments.back().endsAtSourceEnd);
    }
}

MONOSECT_TEST(copy_boundaries_land_on_keyframes) {
    const SyntheticSource source = makeSyntheticSource();
    UserConstraint constraint;
    constraint.size = SizeLimit{.maxBytes = 200000, .minBytes = std::nullopt};
    constraint.preservation = PreservationMode::KeyframeAligned;
    const SplitPlan plan = planFor(source, constraint);
    const StreamPacketTrack* video = source.index.track(0);
    for (const SegmentPlan& segment : plan.segments) {
        if (segment.index == 1) {
            continue;
        }
        CHECK(video->isKeyframeAt(segment.startSeconds));
        // The boundary record has to describe the part that will really be
        // written: the actual position equals the segment start, the explanation
        // is always present, and "exact" is only claimed when the ideal boundary
        // (the one the size or duration budget asked for) *is* a keyframe.
        CHECK(compareRational(segment.startBoundary.actualSeconds, segment.startSeconds) == 0);
        CHECK(segment.startBoundary.explanation.size() > 10);
        CHECK(segment.startBoundary.requested);
        CHECK_EQ(segment.startBoundary.actualSeconds == segment.startBoundary.requestedSeconds,
                 segment.startBoundary.exact);
        CHECK_EQ(subtractRational(segment.startSeconds, segment.startBoundary.requestedSeconds).value(),
                 segment.startBoundary.delta);
    }
}

MONOSECT_TEST(a_duration_limit_shrinks_parts_and_is_respected) {
    const SyntheticSource source = makeSyntheticSource();
    UserConstraint constraint;
    constraint.duration = DurationLimit{Rational{3, 1}};
    constraint.preservation = PreservationMode::KeyframeAligned;
    const SplitPlan plan = planFor(source, constraint);
    CHECK(plan.planned);
    for (const SegmentPlan& segment : plan.segments) {
        CHECK(segment.predictedDuration <= constraint.duration->maxSeconds);
        auto length = subtractRational(segment.endSeconds, segment.startSeconds);
        CHECK(length.has_value());
        CHECK(length.value() <= constraint.duration->maxSeconds);
    }
    CHECK(plan.segments.size() >= 4);
}

MONOSECT_TEST(preview_boundaries_describe_the_cut_that_started_each_part) {
    // Two-second GOPs. A three-second limit asks for cuts at 3, 5, 7 and 9.
    const auto source = makeSyntheticSource(250, 50, 25, 0, 44100, false);
    UserConstraint constraint;
    constraint.duration = DurationLimit{Rational{3}};
    const auto plan = planFor(source, constraint);
    CHECK(plan.planned);
    CHECK_EQ(5u, plan.partCount());
    const auto& first = plan.segments.at(0).startBoundary;
    CHECK(first.reason == BoundaryReason::SourceStart);
    CHECK(!first.requested && first.exact && first.delta.isZero());
    for (std::size_t i = 1; i < plan.partCount(); ++i) {
        const auto& cut = plan.segments[i].startBoundary;
        const Rational requested = addRational(plan.segments[i - 1].startSeconds, Rational{3}).value();
        CHECK(cut.requested && !cut.exact);
        CHECK_EQ(requested, cut.requestedSeconds);
        CHECK_EQ(plan.segments[i - 1].endSeconds, cut.actualSeconds);
        CHECK_EQ(Rational{-1}, cut.delta);
        CHECK(cut.reason == BoundaryReason::KeyframeSearch);
        CHECK(cut.explanation.find(formatDuration(requested)) != std::string::npos);
        CHECK(cut.explanation.find(formatDuration(cut.actualSeconds)) != std::string::npos);
    }
    constraint.duration = DurationLimit{Rational{2}};
    const auto aligned = planFor(source, constraint);
    const auto& exact = aligned.segments.at(1).startBoundary;
    CHECK(exact.requested && exact.exact && exact.delta.isZero());
    CHECK_EQ(Rational{2}, exact.requestedSeconds);
}

MONOSECT_TEST(retries_preserve_the_original_start_even_when_the_end_moves) {
    const auto source = makeSyntheticSource(250, 50, 25, 0, 44100, false);
    UserConstraint constraint;
    constraint.duration = DurationLimit{Rational{3}};
    const auto original = planFor(source, constraint);
    const auto& cut = original.segments.at(1).startBoundary;
    constraint.duration = DurationLimit{Rational{4}};
    SplitPlanner planner(source.model, source.index, constraint, {}, original.sizeModel);
    const auto first = planner.planOnePart(original, Rational{0}, 1, 5, "out");
    CHECK(first && first.value().startBoundary.reason == BoundaryReason::SourceStart);
    CHECK(!first.value().startBoundary.requested);
    const auto larger = planner.planOnePart(original, Rational{2}, 2, 5, "out");
    CHECK(larger && larger.value().endSeconds == Rational{6});
    const auto revised = planner.replanRemaining(original, 1);
    CHECK(revised && revised.value().planned);
    const auto& tail = revised.value().segments.at(1);
    CHECK_EQ(Rational{6}, tail.endSeconds);
    for (const auto* start : {&larger.value().startBoundary, &tail.startBoundary}) {
        CHECK(start->requested && !start->exact);
        CHECK_EQ(Rational{3}, start->requestedSeconds);
        CHECK_EQ(Rational{2}, start->actualSeconds);
        CHECK_EQ(Rational{-1}, start->delta);
        CHECK_EQ(cut.reason, start->reason);
        CHECK_EQ(cut.explanation, start->explanation);
    }
}

MONOSECT_TEST(a_long_split_builds_the_ordered_boundary_grid_once_per_planning_pass) {
    // A keyframe every 0.2 s. The last keyframe inside 0.5 s is at 0.4 s.
    const auto source = makeSyntheticSource(1000, 5, 25, 0, 44100, false);
    UserConstraint constraint;
    constraint.duration = DurationLimit{Rational{1, 2}};
    SplitPlanner planner(source.model, source.index, constraint, {}, {});
    const auto plan = planner.plan("out");
    CHECK(plan && plan.value().planned);
    CHECK_EQ(1, planner.stats().candidateGridBuilds);
    CHECK_EQ(100u, plan.value().partCount());
    for (const auto& part : plan.value().segments) {
        CHECK_EQ((Rational{2 * (part.index - 1), 5}), part.startSeconds);
        CHECK_EQ((Rational{2 * part.index, 5}), part.endSeconds);
    }
    const auto replanned = planner.replanRemaining(plan.value(), 20);
    CHECK(replanned && replanned.value().planned);
    CHECK_EQ(1, planner.stats().candidateGridBuilds);
    CHECK_EQ(plan.value().partCount(), replanned.value().partCount());
    CHECK_EQ(plan.value().segments.at(20).endSeconds, replanned.value().segments.at(20).endSeconds);
    CHECK(replanned.value().segments.back().endsAtSourceEnd);
}

MONOSECT_TEST(reordered_equal_timestamps_have_the_same_cuts_as_one_packet_per_position) {
    const auto source = makeSyntheticSource(250, 50, 25, 0, 44100, false);
    const auto& video = *source.index.track(0);
    StreamPacketTrack reordered(0, video.timebase());
    // Split each packet's bytes across two equal PTS values in reverse order.
    // Even a duplicated keyframe must count as a single possible cut.
    for (auto it = video.packets().rbegin(); it != video.packets().rend(); ++it) {
        auto packet = *it;
        packet.sizeBytes /= 2;
        reordered.add(packet);
        packet.sizeBytes = it->sizeBytes - packet.sizeBytes;
        reordered.add(packet);
    }
    PacketRecord preroll;
    preroll.streamIndex = 0;
    preroll.presentationSeconds = Rational{-1, 25};
    preroll.flags = static_cast<std::uint8_t>(PacketFlag::Discard);
    reordered.add(preroll);
    PacketRecord untimed;
    untimed.streamIndex = 0;
    untimed.presentationSeconds = Rational{0, 0};
    reordered.add(untimed);
    PacketIndex index;
    index.addTrack(std::move(reordered));
    index.finalize();

    for (const auto mode : {PreservationMode::KeyframeAligned, PreservationMode::SmartCut,
                            PreservationMode::FullReEncode}) {
        UserConstraint constraint;
        constraint.preservation = mode;
        constraint.duration = DurationLimit{Rational{3}};
        constraint.size = SizeLimit{.maxBytes = 150'000, .minBytes = std::nullopt};
        const auto expected = planFor(source, constraint);
        SplitPlanner planner(source.model, index, constraint, {}, expected.sizeModel);
        const auto result = planner.plan("out");
        CHECK(expected.planned && result && result.value().planned);
        CHECK_EQ(expected.partCount(), result.value().partCount());
        CHECK_EQ((mode == PreservationMode::KeyframeAligned ? Rational{2} : Rational{1, 25}),
                 planner.stats().gridStep);
        for (std::size_t i = 0; i < expected.partCount() && i < result.value().partCount(); ++i) {
            const auto& part = result.value().segments[i];
            CHECK_EQ(expected.segments[i].startSeconds, part.startSeconds);
            CHECK_EQ(expected.segments[i].endSeconds, part.endSeconds);
            CHECK_EQ(expected.segments[i].predictedPayloadBytes, part.predictedPayloadBytes);
            CHECK_EQ(expected.segments[i].startBoundary.requestedSeconds, part.startBoundary.requestedSeconds);
        }
    }
}

MONOSECT_TEST(an_impossible_part_count_is_refused_with_a_reason) {
    const SyntheticSource source = makeSyntheticSource();
    UserConstraint constraint;
    constraint.size = SizeLimit{.maxBytes = 60000, .minBytes = std::nullopt};
    constraint.maxParts = 2;
    const SplitPlan plan = planFor(source, constraint);
    CHECK(!plan.planned);
    CHECK(plan.failureExplanation.size() > 40);
    CHECK(plan.failureExplanation.find("2") != std::string::npos);
}

MONOSECT_TEST(the_plan_explains_itself_in_json) {
    const SyntheticSource source = makeSyntheticSource();
    UserConstraint constraint;
    constraint.size = SizeLimit{.maxBytes = 200000, .minBytes = std::nullopt};
    const SplitPlan plan = planFor(source, constraint);
    CHECK(plan.planned);
    auto json = parseJson(plan.toJson());
    CHECK(json.has_value());
    CHECK(json.value().find("segments") != nullptr);
    CHECK_EQ(std::string("true"), toText(json.value().find("planned")->asBool().value()));
    const JsonValue* segments = json.value().find("segments");
    CHECK(segments != nullptr && segments->isArray());
    CHECK_EQ(plan.segments.size(), segments->size());
    if (segments != nullptr && segments->size() > 0) {
        const JsonValue* first = segments->at(0);
        CHECK(first != nullptr);
        if (first != nullptr) {
            CHECK(first->find("predicted_bytes")->asInt64().value() <= 200000);
            CHECK(first->find("boundary_exact") != nullptr);
        }
    }
}

MONOSECT_TEST(the_size_model_learns_from_a_measurement) {
    SizeModel model;
    model.seedFromSource("mov,mp4,m4a,3gp,3g2,mj2", 1'000'000, 950'000);
    const ByteCount before = model.predictFileBytes(100'000);
    CHECK(before >= 100'000);

    SizeObservation observation;
    observation.predictedPayloadBytes = 100'000;
    observation.actualPayloadBytes = 100'000;
    observation.actualFileBytes = 140'000;   // a much larger container overhead than assumed
    model.observe(observation);
    CHECK(model.calibrated());
    CHECK(model.predictFileBytes(100'000) >= 140'000);
    CHECK(model.maxPayloadForLimit(150'000) <= 150'000);
}

MONOSECT_TEST(payload_budget_is_maximal_even_at_the_largest_byte_limit) {
    SizeModel model;
    model.seedFromSource("mp4", 1'000'000, 950'000);
    constexpr ByteCount largest = std::numeric_limits<ByteCount>::max();
    for (const auto limit : {ByteCount{150'000}, 7 * kTiB, largest - 1, largest}) {
        const auto budget = model.maxPayloadForLimit(limit);
        CHECK(budget > 0 && budget < limit);
        CHECK(model.overheadAllowance(budget) <= limit - budget);
        if (budget < limit) {
            CHECK(model.overheadAllowance(budget + 1) > limit - (budget + 1));
        }
    }
}

MONOSECT_TEST(replanning_starts_at_the_actual_completed_boundary) {
    const SyntheticSource source = makeSyntheticSource();
    UserConstraint constraint;
    constraint.size = SizeLimit{.maxBytes = 200000, .minBytes = std::nullopt};
    SplitPlan plan = planFor(source, constraint);
    CHECK(plan.segments.size() > 2);
    plan.segments.front().endSeconds = plan.segments[1].endSeconds;
    SplitPlanner planner(source.model, source.index, constraint, {}, plan.sizeModel);
    const auto revised = planner.replanRemaining(plan, 1);
    CHECK(revised.has_value());
    CHECK(revised.value().planned);
    CHECK_EQ(plan.segments.front().endSeconds, revised.value().segments[1].startSeconds);
    CHECK_EQ(plan.segments.front().endSeconds, revised.value().segments.front().endSeconds);
    const auto& corrected = revised.value().segments.at(1).startBoundary;
    CHECK(corrected.reason == BoundaryReason::SafetyMargin);
    CHECK(corrected.requested && corrected.exact && corrected.delta.isZero());
    CHECK_EQ(plan.segments.front().endSeconds, corrected.requestedSeconds);
    CHECK_EQ(corrected.requestedSeconds, corrected.actualSeconds);
    for (std::size_t i = 1; i < revised.value().segments.size(); ++i) {
        CHECK_EQ(revised.value().segments[i - 1].endSeconds, revised.value().segments[i].startSeconds);
    }
    CHECK(revised.value().segments.back().endsAtSourceEnd);
    CHECK(!planner.replanRemaining(plan, plan.segments.size() + 1).has_value());
    const auto tail = planner.planOnePart(plan, plan.segments.back().startSeconds,
                                        plan.segments.back().index, plan.partCount(), "out");
    CHECK(tail.has_value());
    CHECK(tail.value().endsAtSourceEnd);
}

MONOSECT_TEST(a_retry_cannot_publish_an_unplannable_tail_or_break_the_part_count_limit) {
    const auto source = makeSyntheticSource(250, 50, 25, 0, 44100, false);
    UserConstraint constraint;
    constraint.duration = DurationLimit{Rational{2}};
    const auto original = planFor(source, constraint);
    CHECK(original.planned && original.partCount() == 5);

    SizeModel calibrated = original.sizeModel;
    SizeObservation measurement;
    measurement.actualPayloadBytes = 100'000;
    measurement.actualFileBytes = 400'000;
    calibrated.observe(measurement);
    constraint.size = SizeLimit{.maxBytes = 200'000, .minBytes = std::nullopt};
    SplitPlanner smaller(source.model, source.index, constraint, {}, calibrated);
    const auto failed = smaller.replanRemaining(original, 1);
    CHECK(failed && !failed.value().planned);
    CHECK(!failed.value().failureExplanation.empty());
    CHECK_EQ(1u, failed.value().partCount());
    CHECK_EQ(original.segments.front().outputFileName, failed.value().segments.front().outputFileName);
    CHECK_EQ(1u, failed.value().sizeModel.observationCount());

    constraint.size.reset();
    constraint.maxParts = 4;
    SplitPlanner capped(source.model, source.index, constraint, {}, original.sizeModel);
    const auto tooMany = capped.replanRemaining(original, 1);
    CHECK(tooMany && !tooMany.value().planned);
    CHECK(tooMany.value().failureExplanation.find("at most 4") != std::string::npos);
}

MONOSECT_TEST(a_larger_retry_that_consumes_the_tail_still_updates_the_plan_totals) {
    const auto source = makeSyntheticSource(250, 50, 25, 0, 44100, false);
    UserConstraint constraint;
    constraint.duration = DurationLimit{Rational{2}};
    auto original = planFor(source, constraint);
    constraint.duration = DurationLimit{Rational{10}};
    SplitPlanner planner(source.model, source.index, constraint, {}, original.sizeModel);
    const auto larger = planner.planOnePart(original, Rational{0}, 1, 5, "out");
    CHECK(larger && larger.value().endsAtSourceEnd);
    original.segments.front() = larger.value();
    const auto revised = planner.replanRemaining(original, 1);
    CHECK(revised && revised.value().planned);
    CHECK_EQ(1u, revised.value().partCount());
    CHECK_EQ(1, revised.value().segments.front().total);
    CHECK_EQ(Rational{10}, revised.value().predictedTotalDuration);
    CHECK_EQ(larger.value().predictedFileBytes, revised.value().predictedTotalBytes);
}

MONOSECT_TEST(the_source_start_includes_audio_before_the_first_video_frame) {
    SyntheticSource source = makeSyntheticSource();
    PacketIndex shifted;
    for (const auto& original : source.index.tracks()) {
        StreamPacketTrack track(original.streamIndex(), original.timebase());
        for (auto packet : original.packets()) {
            if (original.streamIndex() == 0) {
                packet.presentationSeconds = addRational(packet.presentationSeconds, Rational{1, 1}).value();
                packet.endSeconds = addRational(packet.endSeconds, Rational{1, 1}).value();
            }
            track.add(packet);
        }
        shifted.addTrack(std::move(track));
    }
    shifted.finalize();
    source.index = std::move(shifted);
    UserConstraint constraint;
    constraint.duration = DurationLimit{Rational{3, 1}};
    const auto plan = planFor(source, constraint);
    CHECK(plan.planned);
    CHECK(plan.segments.front().startSeconds.isZero());
}
