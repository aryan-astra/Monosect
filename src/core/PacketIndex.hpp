// MonoSect — the packet and keyframe index.
//
// The index is the only source of truth for "how many bytes are in this time
// range" and "where are the keyframes".  It is built from
// `ffprobe -show_packets`, which reports the compressed size and the file
// position of every packet; that makes byte-exact planning possible without
// decoding anything.
//
// Two things this index deliberately does NOT do:
//  * It does not assume that `pts` is always present.  Packets without a usable
//    timestamp are kept, counted and reported, never silently dropped.
//  * It does not assume that packets arrive in presentation order.  They arrive
//    in decode order, so finalize() establishes presentation order once.
#pragma once

#include "core/Rational.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace monosect::core {

struct ContainerModel;
class JsonValue;

enum class PacketFlag : std::uint8_t {
    None = 0,
    Keyframe = 1u << 0,
    Discard = 1u << 1,
    Corrupt = 1u << 2,
};

[[nodiscard]] constexpr std::uint8_t operator|(PacketFlag a, PacketFlag b) noexcept {
    return static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b);
}

struct PacketRecord {
    int streamIndex = -1;
    std::int64_t ptsTicks = 0;
    std::int64_t dtsTicks = 0;
    std::int64_t durationTicks = 0;
    std::int64_t sizeBytes = 0;
    std::int64_t filePosition = -1;   // -1 when ffprobe did not report `pos`
    std::uint8_t flags = 0;
    bool hasPts = false;
    bool hasDts = false;
    bool hasDuration = false;

    /// Presentation time in seconds, exact.  Falls back to dts when the packet
    /// carries no pts (some subtitle streams); empty when neither is present.
    Rational presentationSeconds;
    /// End of the packet's presentation interval, or the same as the start when
    /// no duration is known.
    Rational endSeconds;

    [[nodiscard]] static std::uint8_t parseFlags(std::string_view text) noexcept;
    [[nodiscard]] bool isKeyframe() const noexcept {
        return (flags & static_cast<std::uint8_t>(PacketFlag::Keyframe)) != 0;
    }
    [[nodiscard]] bool isDiscard() const noexcept {
        return (flags & static_cast<std::uint8_t>(PacketFlag::Discard)) != 0;
    }
};

/// A validated record in demux order. The reference is valid during the call.
using PacketObserver = std::function<void(const PacketRecord&)>;

/// The evidence needed to measure a temporary output without retaining its
/// individual packets or building presentation-order tables.
struct PacketSummary {
    std::size_t packetCount = 0;
    std::int64_t payloadBytes = 0;
    std::optional<bool> firstVideoPacketIsKeyframe;
    std::optional<Rational> firstPresentation;
    std::optional<Rational> lastEnd;

    void include(const PacketRecord& packet);
};

/// All packets of one stream, plus the derived tables used by the planner.
class StreamPacketTrack {
public:
    StreamPacketTrack() = default;
    StreamPacketTrack(int streamIndex, Rational timebase) : streamIndex_(streamIndex), timebase_(timebase) {}

    [[nodiscard]] int streamIndex() const noexcept { return streamIndex_; }
    [[nodiscard]] const Rational& timebase() const noexcept { return timebase_; }
    [[nodiscard]] bool empty() const noexcept { return packets_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return packets_.size(); }
    [[nodiscard]] const std::vector<PacketRecord>& packets() const noexcept { return packets_; }
    [[nodiscard]] std::int64_t totalPayloadBytes() const noexcept { return totalPayloadBytes_; }

    void add(PacketRecord record);
    /// Sorts by presentation time and builds the cumulative tables.  Must be
    /// called after all packets were added.
    void finalize();

    /// Stable presentation order, excluding untimed packets. After finalize(),
    /// rank must be below timedPacketCount() or keyframeCount(), respectively.
    [[nodiscard]] std::size_t timedPacketCount() const noexcept { return timedPacketCount_; }
    [[nodiscard]] const PacketRecord& timedPacket(std::size_t rank) const noexcept {
        return packets_[order_.empty() ? rank : order_[rank]];
    }
    [[nodiscard]] const PacketRecord& keyframe(std::size_t rank) const noexcept {
        return keyframesSorted_.empty() ? timedPacket(rank) : packets_[keyframesSorted_[rank]];
    }
    [[nodiscard]] std::size_t distinctPresentationTimeCount() const noexcept { return distinctTimes_; }
    [[nodiscard]] std::size_t distinctKeyframeTimeCount() const noexcept { return distinctKeyframeTimes_; }

    /// Payload bytes of packets whose presentation time is strictly before `t`.
    [[nodiscard]] std::int64_t bytesBefore(const Rational& t) const;
    /// Payload bytes of packets with `t0 <= pts < t1`.
    [[nodiscard]] std::int64_t bytesInRange(const Rational& t0, const Rational& t1) const;
    /// Number of packets with `t0 <= pts < t1`.
    [[nodiscard]] std::int64_t packetsInRange(const Rational& t0, const Rational& t1) const;

    /// Presentation time of the first/last packet; empty when there is none.
    [[nodiscard]] std::optional<Rational> firstPresentationTime() const;
    [[nodiscard]] std::optional<Rational> lastPresentationTime() const;
    /// End of the last packet's presentation interval.
    [[nodiscard]] std::optional<Rational> lastEndTime() const;

    [[nodiscard]] std::vector<Rational> keyframeTimes() const;
    [[nodiscard]] std::vector<std::int64_t> keyframeTicks() const;
    [[nodiscard]] std::optional<Rational> keyframeAtOrBefore(const Rational& t) const;
    [[nodiscard]] std::optional<Rational> keyframeAtOrAfter(const Rational& t) const;
    [[nodiscard]] bool isKeyframeAt(const Rational& t) const;
    [[nodiscard]] std::size_t keyframeCount() const noexcept { return keyframeCount_; }

    /// True when the stream has packets where dts differs from pts, which means
    /// a copy that starts mid-stream must start at a keyframe to be decodable.
    [[nodiscard]] bool hasReordering() const noexcept { return hasReordering_; }
    /// Packets that carry no usable presentation or decode timestamp.
    [[nodiscard]] std::size_t untimedPacketCount() const noexcept { return untimedPackets_; }

private:
    [[nodiscard]] std::size_t lowerBoundByPresentationTime(const Rational& t) const;

    int streamIndex_ = -1;
    Rational timebase_{1, 1};
    std::vector<PacketRecord> packets_;
    // Omit identity mappings: ordered, fully timed streams use packets_ directly,
    // and an all-keyframe stream (usually audio) shares its presentation order.
    std::vector<std::uint32_t> order_;
    std::vector<std::int64_t> cumulativeBytes_;
    std::vector<std::uint32_t> keyframesSorted_;
    std::size_t timedPacketCount_ = 0;
    std::size_t keyframeCount_ = 0;
    std::size_t distinctTimes_ = 0;
    std::size_t distinctKeyframeTimes_ = 0;
    std::int64_t totalPayloadBytes_ = 0;
    std::size_t untimedPackets_ = 0;
    bool hasReordering_ = false;
    bool finalized_ = false;
};

class PacketIndex {
public:
    [[nodiscard]] bool empty() const noexcept { return tracks().empty(); }
    [[nodiscard]] std::size_t streamCount() const noexcept { return tracks().size(); }

    void addTrack(StreamPacketTrack track);
    void finalize();

    [[nodiscard]] const StreamPacketTrack* track(int streamIndex) const;
    [[nodiscard]] std::vector<const StreamPacketTrack*> tracksOfKind(bool wantVideo) const;
    [[nodiscard]] const std::vector<StreamPacketTrack>& tracks() const noexcept;

    [[nodiscard]] std::int64_t totalPayloadBytes() const noexcept;
    [[nodiscard]] std::int64_t totalPayloadBytesInRange(const Rational& t0, const Rational& t1) const;
    [[nodiscard]] std::size_t totalPacketCount() const noexcept;
    [[nodiscard]] std::size_t untimedPacketCount() const noexcept;
    /// The first video packet in demux order across all streams, before any
    /// timestamp or discard filtering. Empty when the scan saw no video packets.
    [[nodiscard]] std::optional<bool> firstVideoPacketIsKeyframe() const noexcept {
        return firstVideoPacketIsKeyframe_;
    }
    /// Lowest packet position, or -1.  Used to compute how much container
    /// structure precedes the first packet.
    [[nodiscard]] std::int64_t lowestFilePosition() const;

private:
    friend class PacketIndexBuilder;
    // Cached results and job snapshots share the packet tables. All mutation
    // goes through writableTracks() to preserve independent value semantics.
    [[nodiscard]] std::vector<StreamPacketTrack>& writableTracks();
    std::shared_ptr<std::vector<StreamPacketTrack>> tracks_;
    std::optional<bool> firstVideoPacketIsKeyframe_;
};

/// Incrementally builds the same index for streamed and in-memory JSON.
/// The container model must outlive the builder.
class PacketIndexBuilder {
public:
    explicit PacketIndexBuilder(const ContainerModel& model);
    [[nodiscard]] Status append(const JsonValue& packet);
    /// Accept raw ffprobe fields. The caller must supply streamIndex and
    /// sizeBytes. Both append paths derive the exact times from the tick fields.
    [[nodiscard]] Status append(PacketRecord record);
    [[nodiscard]] PacketIndex finish();

private:
    friend class PacketStreamParser;
    PacketIndexBuilder(const ContainerModel& model, PacketObserver onPacket);
    const ContainerModel& model_;
    PacketIndex index_;
    std::optional<PacketSummary> summary_;
    PacketObserver onPacket_;
    std::vector<std::uint32_t> streamCounts_;
    std::int64_t totalBytes_ = 0;
};

/// Parses the `packets` array of an ffprobe run and builds an index.
[[nodiscard]] Result<PacketIndex> buildPacketIndex(
    const JsonValue& packetsArray, const ContainerModel& model,
    std::size_t* packetsWithoutTimestamp = nullptr);

} // namespace monosect::core
