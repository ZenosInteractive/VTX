#pragma once
#include <string>
#include <stdexcept>
#include <cstdint>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <future>
#include <mutex>
#include <thread>
#include "vtx/common/vtx_replay_framing.h"
#include "vtx/common/vtx_types.h"
#include "vtx/common/vtx_concepts.h"
#include "vtx/writer/policies/sinks/durable_file.h"
#include "vtx/writer/policies/sinks/recovery_journal.h"
namespace VTX {

    struct FileSinkPerformanceStats {
        uint64_t serialization_us = 0;
        uint64_t compression_us = 0;
        uint64_t disk_write_us = 0;
    };

    // Called synchronously from the thread doing the work; implementations must be cheap.
    // That is the writer thread, except with Config::async_chunk_commit, where a chunk's
    // OnSerialize / OnCompress / OnDiskWrite come from the sink's own threads -- possibly several at
    // once -- so an observer must then be thread-safe (FileSinkAtomicPerfObserver is).
    // Attach via Config::perf_observer; leave null for zero-cost no-op.
    class IFileSinkPerfObserver {
    public:
        virtual ~IFileSinkPerfObserver() = default;
        virtual void OnSerialize(std::chrono::microseconds us) = 0;
        virtual void OnCompress(std::chrono::microseconds us) = 0;
        virtual void OnDiskWrite(std::chrono::microseconds us) = 0;
    };

    // Default thread-safe collector. Share one instance across sinks to aggregate;
    // one per sink for per-writer measurements.
    class FileSinkAtomicPerfObserver : public IFileSinkPerfObserver {
    public:
        void OnSerialize(std::chrono::microseconds us) override {
            serialization_us_.fetch_add(static_cast<uint64_t>(us.count()), std::memory_order_relaxed);
        }
        void OnCompress(std::chrono::microseconds us) override {
            compression_us_.fetch_add(static_cast<uint64_t>(us.count()), std::memory_order_relaxed);
        }
        void OnDiskWrite(std::chrono::microseconds us) override {
            disk_write_us_.fetch_add(static_cast<uint64_t>(us.count()), std::memory_order_relaxed);
        }
        FileSinkPerformanceStats Snapshot() const {
            return {serialization_us_.load(std::memory_order_relaxed), compression_us_.load(std::memory_order_relaxed),
                    disk_write_us_.load(std::memory_order_relaxed)};
        }
        void Reset() {
            serialization_us_.store(0, std::memory_order_relaxed);
            compression_us_.store(0, std::memory_order_relaxed);
            disk_write_us_.store(0, std::memory_order_relaxed);
        }

    private:
        std::atomic<uint64_t> serialization_us_ {0};
        std::atomic<uint64_t> compression_us_ {0};
        std::atomic<uint64_t> disk_write_us_ {0};
    };

    template <IVtxWriterPolicy Policy>
    class ChunkedFileSink {
    public:
        using SerializerPolicy = Policy;
        using FrameType = typename SerializerPolicy::FrameType;
        using SchemaType = typename SerializerPolicy::SchemaType;
        using HeaderType = typename SerializerPolicy::HeaderType;

        struct Config {
            std::string filename;
            HeaderType header_config;
            bool b_use_compression = true;
            int8_t compression_level = 10;
            bool durable_writes = true;          ///< fsync each chunk to physical disk (crash/power-loss safe).
            bool enable_recovery_journal = true; ///< maintain a ".recovery" sidecar for crash recovery.
            /// Journal every recorded frame (`F` record) before its chunk is flushed. false = only
            /// chunk commits are journaled (`C`/`T`): a crash still recovers every flushed chunk and
            /// loses the frames of the open one, and recording skips the per-frame copy, serialize,
            /// compress and append (plus its fsync with durable_writes).
            bool journal_pending_frames = true;
            uint64_t journal_compact_threshold_bytes = 0;   ///< journal compaction trigger; 0 = journal default.
            IFileSinkPerfObserver* perf_observer = nullptr; ///< optional perf timings; null = no-op.
            /// Commit chunks off the recording thread. A closed chunk is handed off: its serialization
            /// (SaveChunk: the sink takes the frames and destroys them there too), compression,
            /// write, fsync, seek-table entry and journal commit run on the sink's own threads while
            /// recording carries on. So does the assembly of a chunk of frames the writer already
            /// serialized (TakeSerializedChunk, the Protobuf direct path), whose buffers go back to
            /// the writer afterwards; SaveSerializedChunk, which only borrows them, still assembles
            /// on the calling thread. Chunks commit one at a time and in order, so the file is
            /// byte-identical to one written with this off.
            /// - Close() waits for every handed-off chunk. A flush (ReplayWriter::Flush, the facade's
            ///   Flush) only hands the chunk off: it is no longer on disk when the call returns.
            /// - An exception on a sink thread is rethrown by the sink's next call (the next frame's
            ///   journaling, the next chunk, Close) and by every call after it; chunks still waiting
            ///   are dropped and the recovery journal is left for RepairReplayFile.
            /// - A frame's F record (journal_pending_frames) waits only while a chunk's journal commit
            ///   is being written, not for its compression or write.
            bool async_chunk_commit = false;
            /// With async_chunk_commit: chunks handed off and not yet committed, at most. Each one
            /// serializes and compresses on its own thread from the moment it is handed off, so this
            /// many chunks do so in parallel; a hand-off that finds the limit reached waits for the
            /// oldest chunk to commit. Holds up to this many chunks (their frames, then their
            /// payloads) in memory. 0 is taken as 1.
            uint32_t max_pending_chunks = 1;
        };

        explicit ChunkedFileSink(Config config)
            : config_(std::move(config)) {
            if (!file_.Open(config_.filename))
                throw std::runtime_error("VTX: Could not open " + config_.filename);
        }

        /// Without Close(): commits every chunk already handed off (so a crash-repair recovers
        /// it), then stops the sink's threads. Writes no footer.
        ~ChunkedFileSink() { StopCommitter(); }

        ChunkedFileSink(const ChunkedFileSink&) = delete;
        ChunkedFileSink& operator=(const ChunkedFileSink&) = delete;

        void OnSessionStart(const SchemaType& schema) {
            //this writes the vrx format, ie  "VTXP"(protobuff) VTXF(flatbuffer)
            std::string magic_bytes = SerializerPolicy::GetMagicBytes();
            WriteBlob(magic_bytes);

            const auto serialize_start = std::chrono::steady_clock::now();
            std::string header_payload = SerializerPolicy::SerializeHeader(config_.header_config, schema);
            NotifySerialize(serialize_start);
            header_payload = CompressIfBeneficial(std::move(header_payload));
            const Framing::SizePrefix header_prefix =
                Framing::EncodeSizePrefix(static_cast<uint32_t>(header_payload.size()));
            TimedWrite(header_prefix.data(), header_prefix.size());
            TimedWrite(header_payload.data(), header_payload.size());
            TimedSyncOrFlush();

            // Start the crash-recovery journal only once the header is durable. If it
            // cannot be opened cleanly (or its own header write failed), disable it and
            // remove the torn sidecar -- a half-written journal would later block repair,
            // which is worse than recording without one.
            if (config_.enable_recovery_journal) {
                const std::string journal_path = RecoveryJournal::PathFor(config_.filename);
                if (!journal_.Open(journal_path, SerializerPolicy::GetMagicBytes(), config_.durable_writes,
                                   journal_fps_, journal_is_increasing_, config_.b_use_compression,
                                   config_.compression_level)) {
                    journal_.Close();
                    std::remove(journal_path.c_str());
                } else if (config_.journal_compact_threshold_bytes > 0) {
                    journal_.SetCompactThresholdBytes(config_.journal_compact_threshold_bytes);
                }
            } else {
                // Journaling opted out: remove any stale sidecar a previous (crashed)
                // session left for this filename, so it cannot masquerade as recovery
                // state for THIS recording.
                std::remove(RecoveryJournal::PathFor(config_.filename).c_str());
                std::remove(RecoveryJournal::CompactTempFor(RecoveryJournal::PathFor(config_.filename)).c_str());
            }
        }

        // Timing parameters the writer resolved from its config; journaled once ('S'
        // record) so a repair can reconstruct the footer's derived time data (duration,
        // gaps, segments) exactly. Call before OnSessionStart.
        void JournalTiming(float fps, bool is_increasing) {
            journal_fps_ = fps;
            journal_is_increasing_ = is_increasing;
        }

        void SaveChunk(std::vector<std::unique_ptr<FrameType>>& frames, const std::vector<int64_t>& created_utc,
                       int32_t start_frame, int32_t total_frames) {
            if (frames.empty())
                return;
            ThrowIfCommitFailed();

            // The sink takes the frames: with async_chunk_commit they are serialized (and
            // destroyed) on a sink thread, so the caller only hands them over.
            auto make_payload = [this, owned = std::move(frames)](int32_t chunk_index) mutable {
                const auto serialize_start = std::chrono::steady_clock::now();
                std::string payload = SerializerPolicy::SerializeChunk(owned, chunk_index, config_.b_use_compression);
                NotifySerialize(serialize_start);
                owned.clear();
                return payload;
            };
            frames.clear();
            SubmitChunk(std::move(make_payload), start_frame, total_frames);
        }

        /// @brief SaveChunk for frames the writer serialized as it recorded them
        ///        (the writer's direct path): the chunk is assembled from their bytes.
        void SaveSerializedChunk(const std::vector<std::string>& frames, const std::vector<int64_t>& /*created_utc*/,
                                 int32_t start_frame, int32_t total_frames)
            requires requires(const std::vector<std::string>& serialized, int32_t index, bool compressed) {
                         SerializerPolicy::SerializeChunkFromFrames(serialized, index, compressed);
                     }
        {
            if (frames.empty())
                return;
            ThrowIfCommitFailed();

            // Assembled here: the writer refills these frames' buffers as soon as this returns.
            const auto serialize_start = std::chrono::steady_clock::now();
            std::string payload =
                SerializerPolicy::SerializeChunkFromFrames(frames, chunkIndex_, config_.b_use_compression);
            NotifySerialize(serialize_start);
            SubmitChunk([payload = std::move(payload)](int32_t) mutable { return std::move(payload); }, start_frame,
                        total_frames);
        }

        /// @brief SaveSerializedChunk that takes the frames' buffers: the chunk is assembled
        ///        where it is compressed -- on a sink thread with async_chunk_commit, so the caller
        ///        only hands the vector over. Once the chunk is assembled its buffers, emptied with
        ///        their capacity kept, wait in the sink for ReclaimFrameBuffers. Same file either way.
        void TakeSerializedChunk(std::vector<std::string>&& frames, const std::vector<int64_t>& /*created_utc*/,
                                 int32_t start_frame, int32_t total_frames)
            requires requires(const std::vector<std::string>& serialized, int32_t index, bool compressed) {
                         SerializerPolicy::SerializeChunkFromFrames(serialized, index, compressed);
                     }
        {
            if (frames.empty())
                return;
            ThrowIfCommitFailed();

            auto make_payload = [this, owned = std::move(frames)](int32_t chunk_index) mutable {
                const auto serialize_start = std::chrono::steady_clock::now();
                std::string payload =
                    SerializerPolicy::SerializeChunkFromFrames(owned, chunk_index, config_.b_use_compression);
                NotifySerialize(serialize_start);
                ReturnFrameBuffers(owned);
                return payload;
            };
            frames.clear();
            SubmitChunk(std::move(make_payload), start_frame, total_frames);
        }

        /// @brief Moves into @p out the buffers of chunks TakeSerializedChunk has assembled since
        ///        the last call (empty strings, capacity kept), so the writer encodes its next
        ///        frames into them instead of allocating. Callable from the recording thread at
        ///        any time; leaves @p out as it was when none are back yet.
        void ReclaimFrameBuffers(std::vector<std::string>& out) {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            if (out.empty())
                out.swap(returned_buffers_);
            else
                for (auto& buffer : returned_buffers_)
                    out.push_back(std::move(buffer));
            returned_buffers_.clear();
        }

        // Journal a single recorded frame BEFORE it is flushed as part of a chunk, so
        // a crash mid-batch can still recover the in-flight frames (and their times).
        void JournalFrame(const FrameType& frame, int32_t frame_index, int64_t game_time, int64_t created_utc) {
            ThrowIfCommitFailed();
            if (!JournalIsOpen())
                return;
            if (config_.journal_pending_frames) {
                std::vector<std::unique_ptr<FrameType>> one;
                one.push_back(std::make_unique<FrameType>(frame));
                std::string payload = SerializerPolicy::SerializeChunk(one, /*chunk_idx*/ 0, config_.b_use_compression);
                payload = CompressIfBeneficial(std::move(payload));
                std::lock_guard<std::mutex> lock(journal_mutex_);
                journal_.AppendFrame(frame_index, game_time, created_utc, payload);
            }
            // The frame's times are committed with its chunk (`T` records) either way.
            batch_times_.push_back({frame_index, game_time, created_utc});
        }

        /// @brief JournalFrame for a frame already serialized (the writer's direct path): the same journal
        ///        record, from its bytes.
        void JournalSerializedFrame(const std::string& frame_bytes, int32_t frame_index, int64_t game_time,
                                    int64_t created_utc)
            requires requires(const std::vector<std::string>& serialized, int32_t index, bool compressed) {
                         SerializerPolicy::SerializeChunkFromFrames(serialized, index, compressed);
                     }
        {
            ThrowIfCommitFailed();
            if (!JournalIsOpen())
                return;
            if (config_.journal_pending_frames) {
                std::string payload = SerializerPolicy::SerializeChunkFromFrames({frame_bytes}, /*chunk_idx*/ 0,
                                                                                 config_.b_use_compression);
                payload = CompressIfBeneficial(std::move(payload));
                std::lock_guard<std::mutex> lock(journal_mutex_);
                journal_.AppendFrame(frame_index, game_time, created_utc, payload);
            }
            batch_times_.push_back({frame_index, game_time, created_utc});
        }

        void Close(const SessionFooter& footerData) {
            if (!file_.IsOpen())
                return;
            // Every handed-off chunk is committed before the footer indexes them. A failed
            // commit throws here and writes no footer: the journal stays for repair.
            StopCommitter();
            ThrowIfCommitFailed();

            const auto serialize_start = std::chrono::steady_clock::now();
            std::string footer_payload = SerializerPolicy::SerializeFooter(seek_table_, footerData);
            NotifySerialize(serialize_start);
            footer_payload = CompressIfBeneficial(std::move(footer_payload));

            TimedWrite(footer_payload.data(), footer_payload.size());
            WriteBlob(Framing::FooterTrailer(static_cast<uint32_t>(footer_payload.size()),
                                             SerializerPolicy::GetMagicBytes()));
            TimedSyncOrFlush();

            // Clean shutdown: the footer is durable, so the recovery journal is no
            // longer needed. Its absence signals a clean file to the repair path.
            if (journal_.IsOpen()) {
                journal_.Close();
                std::remove(RecoveryJournal::PathFor(config_.filename).c_str());
            }
        }

    private:
        // A chunk on its way to disk: make_payload(chunk_index) returns its serialized (not yet
        // compressed) payload. Committed here (synchronous), or handed to the sink's threads
        // (async_chunk_commit), where make_payload runs too. Takes the chunk's index and its
        // frames' journal times with it, so the next chunk can start filling at once.
        template <typename MakePayload>
        void SubmitChunk(MakePayload make_payload, int32_t start_frame, int32_t total_frames) {
            if (!config_.async_chunk_commit) {
                std::string compressed = CompressIfBeneficial(make_payload(chunkIndex_));
                const int32_t chunk_index = chunkIndex_++;
                CommitChunkPayload(std::move(compressed), chunk_index, start_frame, total_frames, batch_times_);
                batch_times_.clear();
                return;
            }

            const size_t limit = (std::max)(config_.max_pending_chunks, uint32_t {1});
            {
                std::unique_lock<std::mutex> lock(commit_mutex_);
                commit_cv_.wait(lock, [&] {
                    return pending_chunks_.size() < limit || commit_failed_.load(std::memory_order_acquire);
                });
            }
            ThrowIfCommitFailed();

            PendingChunk chunk;
            chunk.chunk_index = chunkIndex_++;
            chunk.start_frame = start_frame;
            chunk.total_frames = total_frames;
            chunk.times = std::move(batch_times_);
            batch_times_.clear();
            chunk.compressed = std::async(
                std::launch::async, [this, make = std::move(make_payload), chunk_index = chunk.chunk_index]() mutable {
                    return CompressIfBeneficial(make(chunk_index));
                });
            {
                std::lock_guard<std::mutex> lock(commit_mutex_);
                pending_chunks_.push_back(std::move(chunk));
                if (!committer_.joinable()) {
                    stop_committer_ = false;
                    committer_ = std::thread([this] { CommitLoop(); });
                }
            }
            commit_cv_.notify_all();
        }

        // The committer thread: commits handed-off chunks one at a time, oldest first --
        // the same writes, in the same order, as the synchronous path. On an exception it
        // records it, drops the chunks still waiting and stops.
        void CommitLoop() {
            for (;;) {
                PendingChunk* chunk = nullptr;
                {
                    std::unique_lock<std::mutex> lock(commit_mutex_);
                    commit_cv_.wait(lock, [&] { return !pending_chunks_.empty() || stop_committer_; });
                    if (pending_chunks_.empty())
                        return; // stopping, and every chunk is committed
                    // The front stays put while the writer appends behind it (a deque's
                    // push_back keeps references to its elements valid).
                    chunk = &pending_chunks_.front();
                }
                try {
                    CommitChunkPayload(chunk->compressed.get(), chunk->chunk_index, chunk->start_frame,
                                       chunk->total_frames, chunk->times);
                } catch (...) {
                    std::deque<PendingChunk> dropped; // destroyed unlocked: each waits for its compression
                    {
                        std::lock_guard<std::mutex> lock(commit_mutex_);
                        commit_error_ = std::current_exception();
                        commit_failed_.store(true, std::memory_order_release);
                        dropped.swap(pending_chunks_);
                    }
                    commit_cv_.notify_all();
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(commit_mutex_);
                    pending_chunks_.pop_front();
                }
                commit_cv_.notify_all();
            }
        }

        // Waits for every handed-off chunk to commit (or for a commit to fail), then ends
        // the committer thread. No-op when it never started.
        void StopCommitter() {
            if (!committer_.joinable())
                return;
            {
                std::lock_guard<std::mutex> lock(commit_mutex_);
                stop_committer_ = true;
            }
            commit_cv_.notify_all();
            committer_.join();
        }

        // An assembled chunk's frame buffers, kept for ReclaimFrameBuffers.
        void ReturnFrameBuffers(std::vector<std::string>& buffers) {
            for (auto& buffer : buffers)
                buffer.clear();
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            if (returned_buffers_.empty())
                returned_buffers_.swap(buffers);
            else
                for (auto& buffer : buffers)
                    returned_buffers_.push_back(std::move(buffer));
            buffers.clear();
        }

        void ThrowIfCommitFailed() const {
            if (commit_failed_.load(std::memory_order_acquire))
                std::rethrow_exception(commit_error_);
        }

        bool JournalIsOpen() {
            std::lock_guard<std::mutex> lock(journal_mutex_);
            return journal_.IsOpen();
        }

        // Writes a chunk's (already compressed) payload durably, then indexes and journals it.
        void CommitChunkPayload(std::string payload, int32_t chunk_index, int32_t start_frame, int32_t total_frames,
                                const std::vector<RecoveryJournal::FrameTime>& times) {
            uint64_t current_offset = file_.Tell();
            const Framing::SizePrefix prefix = Framing::EncodeSizePrefix(static_cast<uint32_t>(payload.size()));

            TimedWrite(prefix.data(), prefix.size());
            TimedWrite(payload.data(), payload.size());
            TimedSyncOrFlush();

            ChunkIndexData indexEntry;
            indexEntry.chunk_index = chunk_index;
            indexEntry.file_offset = current_offset;
            indexEntry.start_frame = start_frame;
            indexEntry.end_frame = total_frames - 1;
            indexEntry.chunk_size_bytes = Framing::ChunkSizeOnDisk(payload.size());
            indexEntry.checksum = Framing::PayloadChecksum(payload);
            seek_table_.push_back(indexEntry);

            // Commit the chunk to the journal AFTER its bytes are durable on disk
            // (data-before-journal): record the chunk (C) plus its frames' times (T).
            // With async commit, F records of the next chunk's frames may already sit
            // before this C record; repair tells them apart by frame index.
            std::lock_guard<std::mutex> lock(journal_mutex_);
            if (journal_.IsOpen())
                journal_.CommitChunk(indexEntry, times);
        }


        void NotifySerialize(std::chrono::steady_clock::time_point start) const {
            if (config_.perf_observer)
                config_.perf_observer->OnSerialize(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start));
        }
        void NotifyCompress(std::chrono::steady_clock::time_point start) const {
            if (config_.perf_observer)
                config_.perf_observer->OnCompress(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start));
        }
        void NotifyDiskWrite(std::chrono::steady_clock::time_point start) const {
            if (config_.perf_observer)
                config_.perf_observer->OnDiskWrite(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start));
        }
        void TimedWrite(const void* data, size_t size) {
            const auto start = std::chrono::steady_clock::now();
            file_.Write(data, size);
            NotifyDiskWrite(start);
        }
        // Getting bytes durable (fsync, or fflush to the OS) IS the disk write and is
        // the dominant, reliably-measurable cost -- so it counts toward disk_write_us.
        // (Timing only the buffered fwrite above rounds to 0 us for small writes on a
        // fast disk, which is both misleading and CI-flaky.)
        void TimedSyncOrFlush() {
            const auto start = std::chrono::steady_clock::now();
            if (config_.durable_writes)
                file_.Sync(); // fsync -> survives power loss
            else
                file_.Flush(); // fflush -> reaches the OS, survives a process crash
            NotifyDiskWrite(start);
        }
        void WriteBlob(const std::string& data) { TimedWrite(data.data(), data.size()); }

        // The shared zstd-if-beneficial rule (vtx_replay_framing.h); only the actual
        // zstd call is timed for the perf observer.
        std::string CompressIfBeneficial(std::string payload) {
            if (!Framing::ShouldCompress(payload.size(), config_.b_use_compression)) {
                return payload;
            }
            const auto compression_start = std::chrono::steady_clock::now();
            payload = Framing::Compress(std::move(payload), config_.compression_level);
            NotifyCompress(compression_start);
            return payload;
        }

        struct PendingChunk {
            std::future<std::string> compressed; // the payload, compressed on its own thread
            int32_t chunk_index = 0;
            int32_t start_frame = 0;
            int32_t total_frames = 0;
            std::vector<RecoveryJournal::FrameTime> times; // its frames' journal times ('T' records)
        };

        Config config_;
        DurableFile file_;
        RecoveryJournal journal_;
        std::mutex journal_mutex_; // the journal is shared by the writer thread (F) and the committer (C/T)
        std::vector<RecoveryJournal::FrameTime> batch_times_; // times of the current un-flushed batch
        float journal_fps_ = 0.0f;                            // writer timing, journaled in the 'S' record
        bool journal_is_increasing_ = true;
        int32_t chunkIndex_ = 0;                 // index of the next chunk handed to SubmitChunk
        std::vector<ChunkIndexData> seek_table_; //Generic tables, format agnostic

        // async_chunk_commit. pending_chunks_ holds every chunk handed off and not yet committed,
        // oldest first; the front is the one the committer is writing.
        std::mutex commit_mutex_;
        std::condition_variable commit_cv_;
        std::deque<PendingChunk> pending_chunks_;
        bool stop_committer_ = false;
        std::atomic<bool> commit_failed_ {false};
        std::exception_ptr commit_error_; // set once, before commit_failed_
        std::thread committer_;           // started by the first async chunk; joined by Close / the destructor

        // TakeSerializedChunk: buffers of assembled chunks, filled on whichever thread assembled
        // them and drained by the recording thread (ReclaimFrameBuffers).
        std::mutex buffer_mutex_;
        std::vector<std::string> returned_buffers_;
    };
}; // namespace VTX
