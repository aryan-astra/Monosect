// MonoSect — the keyframe and packet index (TODO 051-060).
#include "TestSupport.hpp"
#include "Fixtures.hpp"

#include <limits>

using namespace monosect::core;
using namespace monosect::test;

MONOSECT_TEST(index_reports_keyframes_and_reordering) {
    const SyntheticSource source = makeSyntheticSource(250, 50, 25, 432);
    const StreamPacketTrack* video = source.index.track(0);
    CHECK(video != nullptr);
    CHECK_EQ(250u, video->size());
    CHECK_EQ(5u, video->keyframeCount());
    CHECK(compareRational(video->keyframeTimes().front(), Rational{0, 1}) == 0);
    CHECK(compareRational(video->keyframeTimes().back(), Rational{8, 1}) == 0);
    CHECK(video->hasReordering());   // B-frames: dts < pts
    CHECK_EQ(0u, video->untimedPacketCount());
}

MONOSECT_TEST(packet_indexes_share_snapshots_and_detach_before_writing) {
    const auto source = makeSyntheticSource(3, 1, 25, 2);
    PacketIndex copy = source.index;
    CHECK(copy.track(0) == source.index.track(0));
    copy.addTrack(StreamPacketTrack(5, Rational{1, 25}));
    copy.finalize();
    CHECK_EQ(2u, source.index.streamCount());
    CHECK_EQ(3u, copy.streamCount());
    CHECK(source.index.track(5) == nullptr);
    CHECK(copy.track(5) != nullptr);
    CHECK_EQ(source.index.totalPayloadBytes(), copy.totalPayloadBytes());
}

MONOSECT_TEST(ordered_keyframes_share_packet_order_and_keep_equal_times) {
    StreamPacketTrack track(0, Rational{1, 4});
    auto add = [&](std::int64_t tick, std::int64_t size, bool key) {
        PacketRecord packet;
        packet.hasPts = true;
        packet.ptsTicks = tick;
        packet.sizeBytes = size;
        packet.flags = PacketRecord::parseFlags(key ? "K_" : "__");
        packet.presentationSeconds = Rational{tick, 4};
        packet.endSeconds = Rational{tick + 1, 4};
        track.add(packet);
    };
    add(-1, 1, true);
    add(2, 2, true);
    add(2, 4, true);
    add(4, 8, true);
    track.finalize();
    CHECK_EQ(4u, track.timedPacketCount());
    CHECK_EQ(4u, track.keyframeCount());
    CHECK_EQ(3u, track.distinctPresentationTimeCount());
    CHECK_EQ(3u, track.distinctKeyframeTimeCount());
    CHECK(&track.keyframe(2) == &track.packets()[2]);
    CHECK_EQ((std::vector<std::int64_t>{-1, 2, 2, 4}), track.keyframeTicks());
    CHECK_EQ((Rational{-1, 4}), track.firstPresentationTime().value());
    CHECK_EQ((Rational{5, 4}), track.lastEndTime().value());
    CHECK_EQ(6, track.bytesInRange(Rational{1, 2}, Rational{1, 1}));
    CHECK_EQ((Rational{1, 2}), track.keyframeAtOrBefore(Rational{3, 4}).value());
    CHECK_EQ((Rational{1, 2}), track.keyframeAtOrAfter(Rational{1, 2}).value());
    CHECK(!track.keyframeAtOrBefore(Rational{-1, 1}));
    CHECK(!track.keyframeAtOrAfter(Rational{2, 1}));

    // An append after finalization can invalidate both implicit mappings.
    add(0, 16, false);
    add(0, 32, true);
    add(3, 64, false);
    track.finalize();
    CHECK_EQ(7u, track.timedPacketCount());
    CHECK_EQ(5u, track.distinctPresentationTimeCount());
    CHECK_EQ(4u, track.distinctKeyframeTimeCount());
    CHECK_EQ(16, track.timedPacket(1).sizeBytes);
    CHECK_EQ(32, track.keyframe(1).sizeBytes);
    CHECK_EQ(2, track.keyframe(2).sizeBytes);
    CHECK_EQ(4, track.keyframe(3).sizeBytes);
    CHECK_EQ(49, track.bytesBefore(Rational{1, 2}));
    CHECK_EQ(2, track.packetsInRange(Rational{0, 1}, Rational{1, 2}));
    CHECK(!track.isKeyframeAt(Rational{3, 4}));
    CHECK_EQ((Rational{1, 1}), track.keyframeAtOrAfter(Rational{3, 4}).value());
    CHECK_EQ(8, track.packets()[3].sizeBytes);
}

MONOSECT_TEST(reordered_keyframes_skip_untimed_packets_and_preserve_decode_order) {
    auto packets = parseJson(R"([
        {"stream_index":0, "size":8, "pts":4, "flags":"K"},
        {"stream_index":0, "size":1, "flags":"K"},
        {"stream_index":0, "size":2, "dts":-2, "flags":"K"},
        {"stream_index":0, "size":4, "pts":4, "duration":2, "flags":"K"}
    ])");
    CHECK(packets.has_value());
    auto source = makeSyntheticSource(1);
    source.model.streams[0].timebase = Rational{1, 4};
    auto index = buildPacketIndex(packets.value(), source.model);
    CHECK(index.has_value());
    const auto& track = *index.value().track(0);
    CHECK_EQ(3u, track.timedPacketCount());
    CHECK_EQ(3u, track.keyframeCount());
    CHECK_EQ(2u, track.distinctKeyframeTimeCount());
    CHECK_EQ(1u, track.untimedPacketCount());
    CHECK_EQ(15, track.totalPayloadBytes());
    CHECK_EQ(14, track.bytesBefore(Rational{2, 1}));
    CHECK_EQ(2, track.bytesBefore(Rational{1, 1}));
    CHECK(&track.timedPacket(0) == &track.packets()[2]);
    CHECK(&track.keyframe(1) == &track.packets()[0]);
    CHECK(&track.keyframe(2) == &track.packets()[3]);
    CHECK_EQ((Rational{-1, 2}), track.firstPresentationTime().value());
    CHECK_EQ((Rational{3, 2}), track.lastEndTime().value());
    CHECK_EQ((Rational{1, 1}), track.keyframeAtOrAfter(Rational{0, 1}).value());
    CHECK_EQ(0u, index.value().track(1)->timedPacketCount());
}

MONOSECT_TEST(raw_packets_use_shared_validation_and_exact_tick_conversion) {
    auto source = makeSyntheticSource(1);
    source.model.streams[0].index = 7;
    source.model.streams[0].timebase = Rational{1, 48000};
    PacketIndexBuilder builder(source.model);
    PacketRecord packet;
    CHECK(!builder.append(packet).ok());
    packet.streamIndex = 0;
    CHECK(!builder.append(packet).ok());
    packet.streamIndex = 7;
    packet.sizeBytes = -1;
    CHECK(!builder.append(packet).ok());
    packet.sizeBytes = std::numeric_limits<std::int64_t>::max();
    packet.flags = PacketRecord::parseFlags("K_D_C");
    packet.hasDts = true;
    packet.dtsTicks = -1024;
    packet.hasDuration = true;
    packet.durationTicks = 2048;
    CHECK(builder.append(packet).ok());
    packet.streamIndex = 1;
    packet.sizeBytes = 1;
    CHECK(!builder.append(packet).ok());
    const auto index = builder.finish();
    CHECK_EQ(1u, index.totalPacketCount());
    CHECK_EQ(true, index.firstVideoPacketIsKeyframe().value_or(false));
    const auto& first = index.track(7)->timedPacket(0);
    CHECK(first.isDiscard());
    CHECK((first.flags & static_cast<std::uint8_t>(PacketFlag::Corrupt)) != 0);
    CHECK_EQ((Rational{-8, 375}), first.presentationSeconds);
    CHECK_EQ((Rational{8, 375}), first.endSeconds);
    CHECK_EQ(std::numeric_limits<std::int64_t>::max(), index.totalPayloadBytes());
}

MONOSECT_TEST(keyframe_lookup_is_inclusive_at_or_before) {
    const SyntheticSource source = makeSyntheticSource(250, 50, 25, 432);
    const StreamPacketTrack* video = source.index.track(0);
    CHECK(compareRational(video->keyframeAtOrBefore((Rational{5, 1})).value(), Rational{4, 1}) == 0);
    CHECK(compareRational(video->keyframeAtOrBefore((Rational{4, 1})).value(), Rational{4, 1}) == 0);
    CHECK(compareRational(video->keyframeAtOrAfter((Rational{5, 1})).value(), Rational{6, 1}) == 0);
    CHECK(video->isKeyframeAt((Rational{4, 1})));
    CHECK(!video->isKeyframeAt((Rational{5, 1})));
    CHECK(!video->keyframeAtOrBefore(Rational{-1, 1}));
    CHECK(!video->keyframeAtOrAfter(Rational{9, 1}));
    CHECK(video->isKeyframeAt(Rational{0, 1}));
    CHECK(video->isKeyframeAt(Rational{8, 1}));
}

MONOSECT_TEST(ranges_are_half_open) {
    const SyntheticSource source = makeSyntheticSource(250, 50, 25, 432);
    const StreamPacketTrack* video = source.index.track(0);
    // [2 s, 4 s) contains 50 frames: 2.00 ... 3.96, not 4.00.
    CHECK_EQ(50, video->packetsInRange((Rational{2, 1}), (Rational{4, 1})));
    CHECK_EQ(0, video->packetsInRange((Rational{0, 1}), (Rational{0, 1})));
    CHECK_EQ(0, video->packetsInRange((Rational{2, 1}), (Rational{0, 1})));
    CHECK_EQ(250, video->packetsInRange((Rational{0, 1}), (Rational{10, 1})));
    const std::int64_t bytes = video->bytesInRange(Rational{2, 1}, Rational{4, 1});
    CHECK(bytes > 0);
    CHECK(bytes < video->totalPayloadBytes());
}

MONOSECT_TEST(packets_without_timestamps_are_counted_not_guessed) {
    auto root = parseJson(R"({"packets": [
        {"stream_index": 0, "size": "100", "pos": "1000", "flags": "K__"},
        {"stream_index": 0, "size": "100", "pos": "1100", "flags": "__ "}
    ]})");
    CHECK(root.has_value());
    MediaModel model;
    StreamModel video;
    video.index = 0;
    video.kind = StreamKind::Video;
    video.timebase = Rational{1, 1000};
    video.timebaseKnown = true;
    model.streams.push_back(video);

    std::size_t without = 0;
    auto index = parsePacketSection(root.value(), model, &without);
    CHECK(index.has_value());
    CHECK_EQ(2u, without);
    CHECK_EQ(true, index.value().firstVideoPacketIsKeyframe().value_or(false));
    const StreamPacketTrack* track = index.value().track(0);
    CHECK(track != nullptr);
    CHECK_EQ(2u, track->untimedPacketCount());
    CHECK_EQ(0u, track->timedPacketCount());
    CHECK_EQ(0u, track->keyframeCount());
    CHECK_EQ(0u, track->distinctPresentationTimeCount());
    CHECK_EQ(0u, track->distinctKeyframeTimeCount());
    CHECK(!track->firstPresentationTime());
    CHECK(!track->lastEndTime());
    CHECK(!track->keyframeAtOrAfter(Rational{0, 1}));
    CHECK(!track->keyframeAtOrBefore(Rational{0, 1}));
    CHECK_EQ(0, track->packetsInRange((Rational{0, 1}), (Rational{1, 1})));
}

MONOSECT_TEST(packet_index_rejects_invalid_rows_instead_of_silently_skipping_them) {
    const auto source = makeSyntheticSource(3);
    for (const auto* row : {R"([null])", R"([{"size":10}])", R"([{"stream_index":72,"size":1}])",
                            R"([{"stream_index":0,"size":-1}])", R"([{"stream_index":0}])",
                            R"([{"stream_index":0,"size":"9223372036854775807"},{"stream_index":0,"size":1}])"}) {
        auto packets = parseJson(row);
        CHECK(packets.has_value());
        const auto result = buildPacketIndex(packets.value(), source.model);
        CHECK(!result && result.error().code == ErrorCode::ProbeFailed);
    }
}
