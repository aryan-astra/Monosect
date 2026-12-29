#include "core/PacketIndex.hpp"

#include "core/Json.hpp"
#include "core/MediaModel.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <numeric>
#include <ranges>

namespace monosect::core {
namespace {

std::uint64_t magnitudeOf(std::int64_t value) noexcept {
    return value < 0 ? (~static_cast<std::uint64_t>(value) + 1u) : static_cast<std::uint64_t>(value);
}

std::int64_t gcd64(std::uint64_t a, std::uint64_t b) {
    while (b != 0) {
        const std::uint64_t tmp = a % b;
        a = b;
        b = tmp;
    }
    return static_cast<std::int64_t>(a);
}

/// ticks * timebase, exactly, or nullopt when the product does not fit.
std::optional<Rational> ticksToSeconds(std::int64_t ticks, const Rational& timebase) {
    if (!timebase.isValid() || timebase.numerator == 0) {
        return std::nullopt;
    }
    if (timebase.numerator == 1) {
        // Most streams use 1/N. The Rational constructor already reduces it.
        return Rational{ticks, timebase.denominator};
    }
    const std::uint64_t divisor =
        static_cast<std::uint64_t>(std::max<std::int64_t>(1, gcd64(magnitudeOf(ticks), magnitudeOf(timebase.denominator))));
    const std::int64_t reducedTicks = ticks / static_cast<std::int64_t>(divisor);
    const std::int64_t reducedDenominator = timebase.denominator / static_cast<std::int64_t>(divisor);
    const WideProduct product = wideMultiply(reducedTicks, timebase.numerator);
    if (product.high != 0) {
        return std::nullopt;
    }
    const std::int64_t numerator =
        product.negative ? -static_cast<std::int64_t>(product.low) : static_cast<std::int64_t>(product.low);
    return Rational{numerator, reducedDenominator};
}

} // namespace

/// Reads the ffprobe `flags` field ("K_", "K_D", "_D", ...).
std::uint8_t PacketRecord::parseFlags(std::string_view text) noexcept {
    std::uint8_t flags = 0;
    for (const char c : text) {
        switch (c) {
            case 'K': flags |= static_cast<std::uint8_t>(PacketFlag::Keyframe); break;
            case 'D': flags |= static_cast<std::uint8_t>(PacketFlag::Discard); break;
            case 'C': flags |= static_cast<std::uint8_t>(PacketFlag::Corrupt); break;
            default: break;
        }
    }
    return flags;
}

void StreamPacketTrack::add(PacketRecord record) {
    finalized_ = false;
    if (!record.presentationSeconds.isValid()) {
        ++untimedPackets_;
    }
    if (record.hasPts && record.hasDts && record.ptsTicks != record.dtsTicks) {
        hasReordering_ = true;
    }
    totalPayloadBytes_ += record.sizeBytes;
    packets_.push_back(std::move(record));
}

void StreamPacketTrack::finalize() {
    if (finalized_) {
        return;
    }
    timedPacketCount_ = packets_.size() - untimedPackets_;
    keyframeCount_ = 0;
    order_.clear();
    if (untimedPackets_ != 0) {
        order_.reserve(timedPacketCount_);
    }
    bool sorted = true;
    const Rational* previous = nullptr;
    for (std::size_t i = 0; i < packets_.size(); ++i) {
        const PacketRecord& packet = packets_[i];
        if (!packet.presentationSeconds.isValid()) {
            continue;
        }
        if (untimedPackets_ != 0) {
            order_.push_back(static_cast<std::uint32_t>(i));
        }
        if (sorted && previous && packet.presentationSeconds < *previous) {
            sorted = false;
        }
        previous = &packet.presentationSeconds;
        keyframeCount_ += packet.isKeyframe();
    }
    if (!sorted) {
        if (order_.empty()) {
            order_.resize(timedPacketCount_);
            std::iota(order_.begin(), order_.end(), 0u);
        }
        std::stable_sort(order_.begin(), order_.end(), [this](std::uint32_t a, std::uint32_t b) {
            return packets_[a].presentationSeconds < packets_[b].presentationSeconds;
        });
    }

    cumulativeBytes_.clear();
    cumulativeBytes_.reserve(timedPacketCount_ + 1);
    cumulativeBytes_.push_back(0);
    keyframesSorted_.clear();
    if (keyframeCount_ != timedPacketCount_) {
        keyframesSorted_.reserve(keyframeCount_);
    }
    distinctTimes_ = 0;
    distinctKeyframeTimes_ = 0;
    previous = nullptr;
    bool keyframeAtTime = false;
    for (std::size_t rank = 0; rank < timedPacketCount_; ++rank) {
        const auto index = order_.empty() ? static_cast<std::uint32_t>(rank) : order_[rank];
        const auto& packet = packets_[index];
        cumulativeBytes_.push_back(cumulativeBytes_.back() + packet.sizeBytes);
        // Rational normalizes both fields, so identical times have identical
        // components. Count each boundary once without dropping tied packets.
        const auto& time = packet.presentationSeconds;
        if (!previous || time.numerator != previous->numerator || time.denominator != previous->denominator) {
            ++distinctTimes_;
            keyframeAtTime = false;
        }
        previous = &time;
        if (packet.isKeyframe()) {
            if (keyframeCount_ != timedPacketCount_) {
                keyframesSorted_.push_back(index);
            }
            if (!keyframeAtTime) {
                ++distinctKeyframeTimes_;
                keyframeAtTime = true;
            }
        }
    }
    finalized_ = true;
}

std::size_t StreamPacketTrack::lowerBoundByPresentationTime(const Rational& t) const {
    std::size_t low = 0;
    std::size_t high = timedPacketCount_;
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2;
        if (timedPacket(middle).presentationSeconds < t) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

std::int64_t StreamPacketTrack::bytesBefore(const Rational& t) const {
    if (cumulativeBytes_.empty()) {
        return 0;
    }
    return cumulativeBytes_[lowerBoundByPresentationTime(t)];
}

std::int64_t StreamPacketTrack::bytesInRange(const Rational& t0, const Rational& t1) const {
    if (compareRational(t1, t0) <= 0) {
        return 0;
    }
    return bytesBefore(t1) - bytesBefore(t0);
}

std::int64_t StreamPacketTrack::packetsInRange(const Rational& t0, const Rational& t1) const {
    if (t1 <= t0) {
        return 0;
    }
    const std::size_t first = lowerBoundByPresentationTime(t0);
    const std::size_t last = lowerBoundByPresentationTime(t1);
    return static_cast<std::int64_t>(last - first);
}

std::optional<Rational> StreamPacketTrack::firstPresentationTime() const {
    if (timedPacketCount_ == 0) {
        return std::nullopt;
    }
    return timedPacket(0).presentationSeconds;
}

std::optional<Rational> StreamPacketTrack::lastPresentationTime() const {
    if (timedPacketCount_ == 0) {
        return std::nullopt;
    }
    return timedPacket(timedPacketCount_ - 1).presentationSeconds;
}

std::optional<Rational> StreamPacketTrack::lastEndTime() const {
    if (timedPacketCount_ == 0) {
        return std::nullopt;
    }
    const PacketRecord& last = timedPacket(timedPacketCount_ - 1);
    if (last.endSeconds.isValid() && last.endSeconds.denominator != 0 &&
        compareRational(last.endSeconds, last.presentationSeconds) >= 0) {
        return last.endSeconds;
    }
    return last.presentationSeconds;
}

std::vector<Rational> StreamPacketTrack::keyframeTimes() const {
    std::vector<Rational> times;
    times.reserve(keyframeCount_);
    for (std::size_t i = 0; i < keyframeCount_; ++i) {
        times.push_back(keyframe(i).presentationSeconds);
    }
    return times;
}

std::vector<std::int64_t> StreamPacketTrack::keyframeTicks() const {
    std::vector<std::int64_t> ticks;
    ticks.reserve(keyframeCount_);
    for (std::size_t i = 0; i < keyframeCount_; ++i) {
        ticks.push_back(keyframe(i).ptsTicks);
    }
    return ticks;
}

std::optional<Rational> StreamPacketTrack::keyframeAtOrBefore(const Rational& t) const {
    const auto ranks = std::views::iota(std::size_t{0}, keyframeCount_);
    const auto after = std::ranges::upper_bound(ranks, t, std::less<>{},
        [this](std::size_t rank) { return keyframe(rank).presentationSeconds; });
    if (after == ranks.begin()) {
        return std::nullopt;
    }
    return keyframe(*(after - 1)).presentationSeconds;
}

std::optional<Rational> StreamPacketTrack::keyframeAtOrAfter(const Rational& t) const {
    const auto ranks = std::views::iota(std::size_t{0}, keyframeCount_);
    const auto at = std::ranges::lower_bound(ranks, t, std::less<>{},
        [this](std::size_t rank) { return keyframe(rank).presentationSeconds; });
    if (at == ranks.end()) {
        return std::nullopt;
    }
    return keyframe(*at).presentationSeconds;
}

bool StreamPacketTrack::isKeyframeAt(const Rational& t) const {
    const auto at = keyframeAtOrAfter(t);
    return at && *at == t;
}

const std::vector<StreamPacketTrack>& PacketIndex::tracks() const noexcept {
    static const std::vector<StreamPacketTrack> emptyTracks;
    return tracks_ ? *tracks_ : emptyTracks;
}

std::vector<StreamPacketTrack>& PacketIndex::writableTracks() {
    if (!tracks_) {
        tracks_ = std::make_shared<std::vector<StreamPacketTrack>>();
    } else if (tracks_.use_count() != 1) {
        tracks_ = std::make_shared<std::vector<StreamPacketTrack>>(*tracks_);
    }
    return *tracks_;
}

void PacketIndex::addTrack(StreamPacketTrack track) {
    writableTracks().push_back(std::move(track));
}

void PacketIndex::finalize() {
    auto& entries = writableTracks();
    for (auto& track : entries) {
        track.finalize();
    }
    std::sort(entries.begin(), entries.end(), [](const StreamPacketTrack& a, const StreamPacketTrack& b) {
        return a.streamIndex() < b.streamIndex();
    });
}

const StreamPacketTrack* PacketIndex::track(int streamIndex) const {
    for (const auto& track : tracks()) {
        if (track.streamIndex() == streamIndex) {
            return &track;
        }
    }
    return nullptr;
}

std::vector<const StreamPacketTrack*> PacketIndex::tracksOfKind(bool wantVideo) const {
    // The caller decides which streams matter; this helper only splits the video
    // tracks out by looking at the model-independent heuristics the caller passed
    // in.  The planner uses the media model instead.
    std::vector<const StreamPacketTrack*> out;
    for (const auto& track : tracks()) {
        if (wantVideo == (track.streamIndex() >= 0 && track.hasReordering())) {
            out.push_back(&track);
        }
    }
    return out;
}

std::int64_t PacketIndex::totalPayloadBytes() const noexcept {
    std::int64_t total = 0;
    for (const auto& track : tracks()) {
        total += track.totalPayloadBytes();
    }
    return total;
}

std::int64_t PacketIndex::totalPayloadBytesInRange(const Rational& t0, const Rational& t1) const {
    std::int64_t total = 0;
    for (const auto& track : tracks()) {
        total += track.bytesInRange(t0, t1);
    }
    return total;
}

std::size_t PacketIndex::totalPacketCount() const noexcept {
    std::size_t count = 0;
    for (const auto& track : tracks()) {
        count += track.size();
    }
    return count;
}

std::size_t PacketIndex::untimedPacketCount() const noexcept {
    std::size_t count = 0;
    for (const auto& track : tracks()) {
        count += track.untimedPacketCount();
    }
    return count;
}

std::int64_t PacketIndex::lowestFilePosition() const {
    std::int64_t lowest = -1;
    for (const auto& track : tracks()) {
        for (const auto& packet : track.packets()) {
            if (packet.filePosition < 0) {
                continue;
            }
            if (lowest < 0 || packet.filePosition < lowest) {
                lowest = packet.filePosition;
            }
        }
    }
    return lowest;
}

void PacketSummary::include(const PacketRecord& packet) {
    ++packetCount;
    payloadBytes += packet.sizeBytes;
    if (packet.isDiscard() || !packet.presentationSeconds.isValid()) {
        return;
    }
    if (!firstPresentation || packet.presentationSeconds < *firstPresentation) {
        firstPresentation = packet.presentationSeconds;
    }
    if (packet.endSeconds.isValid() && (!lastEnd || packet.endSeconds > *lastEnd)) {
        lastEnd = packet.endSeconds;
    }
}

PacketIndexBuilder::PacketIndexBuilder(const ContainerModel& model, PacketObserver onPacket)
    : model_(model), summary_(std::in_place), onPacket_(std::move(onPacket)), streamCounts_(model.streams.size()) {}

PacketIndexBuilder::PacketIndexBuilder(const ContainerModel& model) : model_(model) {
    // Keep an empty track for every stream, even if it never has a packet.
    auto& tracks = index_.writableTracks();
    tracks.reserve(model.streams.size());
    for (const auto& stream : model.streams) {
        tracks.emplace_back(stream.index, stream.timebase);
    }
}

Status PacketIndexBuilder::append(const JsonValue& element) {
    const JsonValue* streamIndexValue = element.find("stream_index");
    const auto streamIndex = streamIndexValue ? streamIndexValue->asInt64() : std::nullopt;
    PacketRecord record;
    if (streamIndex && *streamIndex >= 0 && *streamIndex <= std::numeric_limits<int>::max()) {
        record.streamIndex = static_cast<int>(*streamIndex);
    }
    const JsonValue* size = element.find("size");
    record.sizeBytes = size ? size->asInt64().value_or(-1) : -1;
    if (const JsonValue* pts = element.find("pts"); pts != nullptr) {
        if (auto value = pts->asInt64(); value.has_value()) {
            record.ptsTicks = *value;
            record.hasPts = true;
        }
    }
    if (const JsonValue* dts = element.find("dts"); dts != nullptr) {
        if (auto value = dts->asInt64(); value.has_value()) {
            record.dtsTicks = *value;
            record.hasDts = true;
        }
    }
    if (const JsonValue* duration = element.find("duration"); duration != nullptr) {
        if (auto value = duration->asInt64(); value.has_value()) {
            record.durationTicks = *value;
            record.hasDuration = true;
        }
    }
    if (const JsonValue* positionValue = element.find("pos"); positionValue != nullptr) {
        if (auto value = positionValue->asInt64(); value.has_value()) {
            record.filePosition = *value;
        }
    }
    if (const JsonValue* flags = element.find("flags"); flags != nullptr) {
        if (auto text = flags->asString(); text.has_value()) {
            record.flags = PacketRecord::parseFlags(*text);
        }
    }
    return append(std::move(record));
}

Status PacketIndexBuilder::append(PacketRecord record) {
    if (record.streamIndex < 0) {
        return makeError(ErrorCode::ProbeFailed, "ffprobe returned a packet without a valid stream index.");
    }

    // ffprobe normally lists streams in index order. Retain support for sparse
    // and reordered stream descriptions without allocating by a supplied index.
    std::size_t position = static_cast<std::size_t>(record.streamIndex);
    if (position >= model_.streams.size() || model_.streams[position].index != record.streamIndex) {
        position = 0;
        while (position < model_.streams.size() && model_.streams[position].index != record.streamIndex) {
            ++position;
        }
        if (position == model_.streams.size()) {
            return makeError(ErrorCode::ProbeFailed, "ffprobe returned a packet for an unknown stream.",
                             "stream " + std::to_string(record.streamIndex));
        }
    }
    const StreamModel& stream = model_.streams[position];
    auto* track = summary_ ? nullptr : &index_.writableTracks()[position];
    const auto streamCount = track ? track->size() : streamCounts_[position];
    if (record.sizeBytes < 0 || record.sizeBytes > std::numeric_limits<std::int64_t>::max() - totalBytes_ ||
        streamCount >= std::numeric_limits<std::uint32_t>::max()) {
        return makeError(ErrorCode::ProbeFailed, "ffprobe returned an invalid packet size or too many packets.");
    }
    totalBytes_ += record.sizeBytes;

    auto& firstVideo = summary_ ? summary_->firstVideoPacketIsKeyframe : index_.firstVideoPacketIsKeyframe_;
    if (stream.isVideo() && !firstVideo.has_value()) {
        firstVideo = record.isKeyframe();
    }

    const bool haveTimestamp = record.hasPts || record.hasDts;
    const std::int64_t referenceTicks = record.hasPts ? record.ptsTicks : record.dtsTicks;
    std::optional<Rational> seconds;
    if (haveTimestamp && stream.timebaseKnown) {
        seconds = ticksToSeconds(referenceTicks, stream.timebase);
    }
    // Untimed packets keep their byte count but never contribute to a range.
    record.presentationSeconds = seconds.value_or(Rational{0, 0});
    record.endSeconds = record.presentationSeconds;
    if (seconds && record.hasDuration && record.durationTicks > 0) {
        if (auto durationSeconds = ticksToSeconds(record.durationTicks, stream.timebase);
            durationSeconds.has_value()) {
            if (auto end = addRational(*seconds, *durationSeconds); end.has_value()) {
                record.endSeconds = end.value();
            }
        }
    }
    if (!record.endSeconds.isValid() || record.endSeconds.denominator == 0) {
        record.endSeconds = record.presentationSeconds;
    }
    if (track) {
        track->add(std::move(record));
    } else {
        ++streamCounts_[position];
        summary_->include(record);
        if (onPacket_) {
            onPacket_(record);
        }
    }
    return Status::success();
}

PacketIndex PacketIndexBuilder::finish() {
    index_.finalize();
    return std::move(index_);
}

Result<PacketIndex> buildPacketIndex(const JsonValue& packetsArray, const ContainerModel& model,
                                     std::size_t* packetsWithoutTimestamp) {
    if (!packetsArray.isArray()) {
        return Error{ErrorCode::ProbeFailed, "ffprobe did not return a packet list.",
                     "the `packets` member is missing or is not an array",
                     "This is a bug in MonoSect or an unexpected ffprobe version."};
    }
    PacketIndexBuilder builder(model);
    for (const auto& element : packetsArray.items()) {
        if (auto status = builder.append(element); !status.ok()) {
            return status.error;
        }
    }
    auto index = builder.finish();
    if (packetsWithoutTimestamp != nullptr) {
        *packetsWithoutTimestamp = index.untimedPacketCount();
    }
    return index;
}

} // namespace monosect::core
