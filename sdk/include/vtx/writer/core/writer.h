#pragma once
#include <concepts>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>
#include <optional>
#include "vtx/common/vtx_types.h"
#include "vtx/common/vtx_types_helpers.h"
#include "vtx/common/vtx_frame_accessor.h"
#include "vtx/writer/core/chunk_close_mode.h"
#include "vtx/writer/core/vtx_frame_mutation_view.h"
#include "vtx/writer/core/vtx_frame_post_processor.h"
#include "vtx/writer/core/vtx_writer_result.h"

#include <algorithm>
#include <string>


namespace VTX {
    namespace ChunkingPolicy {
        struct ThresholdChunkPolicy {
            int32_t max_frames = 1000;
            size_t max_bytes = 100 * 1024 * 1024;
            ChunkCloseMode mode = ChunkCloseMode::FirstReached;
            bool ShouldFlush(size_t current_count, size_t current_bytes, size_t next_frame_size) const {
                const bool frames_reached = current_count >= (size_t)max_frames;
                const bool bytes_reached = current_bytes + next_frame_size >= max_bytes;
                switch (mode) {
                case ChunkCloseMode::FrameCount:
                    return frames_reached;
                case ChunkCloseMode::ByteSize:
                    return bytes_reached;
                case ChunkCloseMode::FirstReached:
                default:
                    return frames_reached || bytes_reached;
                }
            }
        };

        struct InstantFlushPolicy {
            bool ShouldFlush(size_t, size_t, size_t) const { return true; }
        };
    } // namespace ChunkingPolicy


    // The serializer's direct encoder (Serializer::DirectEncoder), named only when it has one.
    template <typename Serializer, typename = void>
    struct DirectEncoderOf {
        using type = void;
    };
    template <typename Serializer>
    struct DirectEncoderOf<Serializer, std::void_t<typename Serializer::DirectEncoder>> {
        using type = typename Serializer::DirectEncoder;
    };

    template <typename SinkPolicy, typename ChunkingPolicy = ChunkingPolicy::ThresholdChunkPolicy>
    class ReplayWriter {
    public:
        using Serializer = typename SinkPolicy::SerializerPolicy;
        using FrameType = typename SinkPolicy::FrameType;
        using SchemaType = typename SinkPolicy::SchemaType;

        struct Config {
            typename SinkPolicy::Config sink_config;
            float default_fps = 60.0f;
            bool is_increasing = true;
            ChunkingPolicy chunker_config;
            std::string schema_json_path;
            std::string schema_json_content;                      // in-memory schema JSON (wins over schema_json_path)
            std::shared_ptr<VTX::SchemaRegistry> schema_registry; // pre-built registry (wins over content/path)
            bool retain_finalized_snapshot = false;
        };

        ReplayWriter(Config config)
            : sink_(config.sink_config)
            , chunker_(config.chunker_config)
            , registry_({})
            , sanitizer_(nullptr) {
            retain_snapshot_ = config.retain_finalized_snapshot;
            timer_.Setup(config.default_fps, config.is_increasing);
            // Schema source precedence: injected registry > in-memory JSON content > file path.
            if (config.schema_registry) {
                registry_ = *config.schema_registry;
            } else if (!config.schema_json_content.empty()) {
                registry_.LoadFromRawString(config.schema_json_content);
            } else {
                registry_.LoadFromJson(config.schema_json_path);
            }
            // Journal the resolved timing before the session opens, so a crash-repair can
            // reconstruct the footer's derived time data (duration/gaps/segments) exactly.
            sink_.JournalTiming(config.default_fps, config.is_increasing);
            auto schema = Serializer::CreateSchema(registry_);
            sink_.OnSessionStart(schema);
            frame_accessor_.InitializeFromCache(registry_.GetPropertyCache());
        }

        ~ReplayWriter() {
            if (post_processor_) {
                try {
                    post_processor_->Clear();
                } catch (...) {}
            }
        }

        RecordResult TryRecordFrame(VTX::Frame& native_frame,
                                    const VTX::GameTime::GameTimeRegister& game_time_register) {
            timer_.CreateSnapshot();

            if (!timer_.AddTimeRegistry(game_time_register)) {
                timer_.Rollback();
                return RecordResult::MadeRejected(VtxErrorCode::GameTimeRejected,
                                                  "game-time registry rejected by the timer");
            }

            const int32_t prospective_index = total_frames_ + 1;
            if (!timer_.ResolveGameTimes(prospective_index)) {
                timer_.Rollback();
                return RecordResult::MadeRejected(VtxErrorCode::GameTimeRejected,
                                                  "game-time could not be resolved (non-monotonic / invalid)");
            }

            if (post_processor_) {
                FrameMutationView view(native_frame, frame_accessor_);
                FramePostProcessContext ctx;
                ctx.global_frame_index = total_frames_;
                ctx.chunk_local_frame_index = static_cast<int32_t>(PendingFrameCount());
                ctx.chunk_index = chunks_flushed_;
                ctx.schema_version = 0;
                ctx.frame_accessor = &frame_accessor_;
                ctx.previous_frame = nullptr;
                try {
                    post_processor_->Process(view, ctx);
                } catch (const std::exception& e) {
                    (void)e;
                } catch (...) {}
                view.Freeze();
            }

            std::string bucket_detail;
            if (!NormalizeBucketsToSchema(native_frame, bucket_detail)) {
                timer_.Rollback();
                return RecordResult::MadeRejected(VtxErrorCode::BucketUnresolved, std::move(bucket_detail));
            }

            std::string validation_detail;
            if (!FinalizeFrame(native_frame, validation_detail)) {
                timer_.Rollback();
                return RecordResult::MadeRejected(VtxErrorCode::EntityTypeUnresolved, std::move(validation_detail));
            }

            if (retain_snapshot_) {
                last_finalized_ = native_frame;
                has_last_finalized_ = true;
            }

            // THE DIRECT PATH (kEncodesDirect): the frame is encoded straight to its bytes, read in place --
            // no serializer message is built, and the caller's frame is left as it was but for its content
            // hashes -- so a flush only assembles the chunk. Otherwise the serializer's own frame.
            std::unique_ptr<FrameType> sink_frame;
            std::string frame_bytes;
            size_t frame_size = 0;
            if constexpr (kEncodesDirect) {
                frame_bytes = TakeByteBuffer();
                frame_size = encoder_.EncodeFrame(native_frame, frame_bytes);
            } else {
                sink_frame = Serializer::FromNative(std::move(native_frame));
                frame_size = Serializer::GetFrameSize(*sink_frame);
            }

            if (PendingFrameCount() > 0 &&
                chunker_.ShouldFlush(PendingFrameCount(), current_chunk_bytes_, frame_size)) {
                Flush();
            }

            const int32_t assigned_index = total_frames_;
            total_frames_++;
            current_chunk_bytes_ += frame_size;

            // Journal the frame (payload + resolved times) before it joins the pending
            // batch, so a crash before the next flush can still recover it.
            const auto& game_times = timer_.GetGameTime();
            const auto& created_utc = timer_.GetCreatedUtc();
            const int64_t frame_game_time = game_times.empty() ? 0 : game_times.back();
            const int64_t frame_created_utc = created_utc.empty() ? 0 : created_utc.back();
            if constexpr (kEncodesDirect) {
                sink_.JournalSerializedFrame(frame_bytes, assigned_index, frame_game_time, frame_created_utc);
                pending_bytes_.push_back(std::move(frame_bytes));
            } else {
                sink_.JournalFrame(*sink_frame, assigned_index, frame_game_time, frame_created_utc);
                pending_frames_.push_back(std::move(sink_frame));
            }
            return RecordResult::MadeWritten(assigned_index);
        }

        void RecordFrame(VTX::Frame& native_frame, const VTX::GameTime::GameTimeRegister& game_time_register) {
            (void)TryRecordFrame(native_frame, game_time_register);
        }

        void Flush() {
            if (PendingFrameCount() == 0)
                return;

            int32_t start_frame = total_frames_ - static_cast<int32_t>(PendingFrameCount());
            auto time_chunk = timer_.GetLastChunkCreatedUtc();
            if constexpr (kSinkTakesFrames) {
                // The sink takes the chunk's buffers (and may assemble it on its own thread); they
                // come back through ReclaimFrameBuffers once it is assembled.
                const size_t frame_count = pending_bytes_.size();
                sink_.TakeSerializedChunk(std::move(pending_bytes_), time_chunk, start_frame, total_frames_);
                pending_bytes_.clear();
                pending_bytes_.reserve(frame_count);
            } else if constexpr (kEncodesDirect) {
                sink_.SaveSerializedChunk(pending_bytes_, time_chunk, start_frame, total_frames_);
                // The chunk is written; its buffers hold the next chunk's frames.
                for (auto& bytes : pending_bytes_)
                    byte_buffers_.push_back(std::move(bytes));
                pending_bytes_.clear();
            } else {
                sink_.SaveChunk(pending_frames_, time_chunk, start_frame, total_frames_);
                pending_frames_.clear();
            }
            current_chunk_bytes_ = 0;
            ++chunks_flushed_;
            timer_.UpdateChunkStartIndex();
        }

        void Stop() {
            Flush();
            VTX::SessionFooter footer_data;
            footer_data.total_frames = total_frames_;
            footer_data.duration_seconds = timer_.GetDuration();

            const auto& v_gametime = timer_.GetGameTime();
            const auto& v_utc = timer_.GetCreatedUtc();
            const auto& v_gaps = timer_.GetTimelineGaps();
            const auto& v_seg = timer_.GetGameSegments();

            footer_data.game_times = &v_gametime;
            footer_data.created_utc = &v_utc;
            footer_data.gaps = &v_gaps;
            footer_data.segments = &v_seg;

            sink_.Close(footer_data);
        }

        VTX::SchemaRegistry& GetRegistry() { return registry_; }

        const VTX::Frame* GetLastFinalizedFrame() const { return has_last_finalized_ ? &last_finalized_ : nullptr; }

        const VTX::PropertyContainer* FindEntity(const std::string& bucket_name, const std::string& unique_id) const {
            if (!has_last_finalized_) {
                return nullptr;
            }
            const VTX::Bucket& bucket = last_finalized_.GetBucket(bucket_name);
            const size_t count = std::min(bucket.unique_ids.size(), bucket.entities.size());
            for (size_t i = 0; i < count; ++i) {
                if (bucket.unique_ids[i] == unique_id) {
                    return &bucket.entities[i];
                }
            }
            return nullptr;
        }

        void SetPostProcessor(std::shared_ptr<IFramePostProcessor> processor) {
            if (processor) {
                FramePostProcessorInitContext init_ctx;
                init_ctx.frame_accessor = &frame_accessor_;
                init_ctx.total_frames = 0;
                init_ctx.schema_version = 0;
                init_ctx.format_major = 0;
                init_ctx.format_minor = 0;
                try {
                    processor->Init(init_ctx);
                } catch (...) {
                    throw;
                }
            }
            post_processor_ = std::move(processor);
        }

        std::shared_ptr<IFramePostProcessor> GetPostProcessor() const { return post_processor_; }

        void ClearPostProcessor() {
            auto outgoing = std::move(post_processor_);
            post_processor_.reset();
            if (outgoing) {
                try {
                    outgoing->Clear();
                } catch (...) {}
            }
        }

    private:
        // Rearranges the frame's buckets into the schema-declared layout so that
        // bucket index i always holds the bucket named by the schema's "buckets"[i].
        // Declared buckets missing from the frame are created empty; a bucket the
        // schema does not declare rejects the frame. Schemas without a "buckets"
        // array leave the frame untouched (legacy behavior).
        bool NormalizeBucketsToSchema(VTX::Frame& frame, std::string& out_detail) {
            const std::vector<std::string>& schema_buckets = registry_.GetBucketNames();
            if (schema_buckets.empty()) {
                return true;
            }

            auto& buckets = frame.GetMutableBuckets();

            if (frame.bucket_map.empty() && !buckets.empty()) {
                // Positionally built frame (no names): adopt the schema layout as-is.
                if (buckets.size() > schema_buckets.size()) {
                    out_detail = "frame has " + std::to_string(buckets.size()) +
                                 " unnamed buckets but the schema declares only " +
                                 std::to_string(schema_buckets.size());
                    return false;
                }
                buckets.resize(schema_buckets.size());
                for (size_t i = 0; i < schema_buckets.size(); ++i) {
                    frame.bucket_map[schema_buckets[i]] = i;
                }
                return true;
            }

            if (frame.bucket_map.size() != buckets.size()) {
                out_detail = "frame contains buckets with no name; cannot map them onto the schema 'buckets' layout";
                return false;
            }

            // Already the schema's layout (a FrameBuilder frame): nothing to move.
            if (buckets.size() == schema_buckets.size()) {
                bool laid = true;
                for (size_t i = 0; laid && i < schema_buckets.size(); ++i) {
                    const auto it = frame.bucket_map.find(schema_buckets[i]);
                    laid = it != frame.bucket_map.end() && it->second == i;
                }
                if (laid)
                    return true;
            }

            for (const auto& [name, idx] : frame.bucket_map) {
                if (std::find(schema_buckets.begin(), schema_buckets.end(), name) == schema_buckets.end()) {
                    out_detail = "bucket '" + name + "' is not declared in the schema 'buckets' array";
                    return false;
                }
            }

            std::vector<VTX::Bucket> ordered(schema_buckets.size());
            std::map<std::string, size_t> ordered_map;
            for (size_t i = 0; i < schema_buckets.size(); ++i) {
                auto it = frame.bucket_map.find(schema_buckets[i]);
                if (it != frame.bucket_map.end()) {
                    ordered[i] = std::move(buckets[it->second]);
                }
                ordered_map[schema_buckets[i]] = i;
            }
            buckets = std::move(ordered);
            frame.bucket_map = std::move(ordered_map);
            return true;
        }

        bool FinalizeFrame(VTX::Frame& frame, std::string& out_detail) {
            for (auto& bucket : frame.GetMutableBuckets()) {
                for (auto& entity : bucket.entities) {
                    if (entity.entity_type_id < 0) {
                        out_detail = "frame contains an entity whose type does not resolve to a schema struct";
                        return false;
                    }
                }
            }
            // The serializer hashes every container as it writes it (ToProto / ToFlat), so the hashes are
            // stored here only for the retained snapshot, which is read before the serializer runs.
            if (retain_snapshot_) {
                for (auto& bucket : frame.GetMutableBuckets())
                    for (auto& entity : bucket.entities)
                        Helpers::StoreContainerHashes(entity);
            }
            return true;
        }

        // THE DIRECT PATH: a serializer with a direct encoder (Serializer::DirectEncoder, which encodes a native
        // frame to exactly the bytes of its own frame message) and a sink that journals and writes those bytes
        // (JournalSerializedFrame, SaveSerializedChunk).
        static constexpr bool kEncodesDirect =
            requires { typename Serializer::DirectEncoder; } &&
            requires(SinkPolicy & sink, const std::string& bytes, const std::vector<std::string>& frames,
                     const std::vector<int64_t>& times, int32_t index, int32_t start, int32_t total, int64_t t) {
                sink.JournalSerializedFrame(bytes, index, t, t);
                sink.SaveSerializedChunk(frames, times, start, total);
            };

        // The direct path with a sink that takes a chunk's frame buffers (TakeSerializedChunk) and hands
        // them back once it is assembled (ReclaimFrameBuffers), instead of borrowing them for the call.
        static constexpr bool kSinkTakesFrames =
            kEncodesDirect &&
            requires(SinkPolicy & sink, std::vector<std::string>&& frames, std::vector<std::string>& buffers,
                     const std::vector<int64_t>& times, int32_t start, int32_t total) {
                sink.TakeSerializedChunk(std::move(frames), times, start, total);
                sink.ReclaimFrameBuffers(buffers);
            };

        struct NoEncoder {};
        using Encoder = std::conditional_t<kEncodesDirect, typename DirectEncoderOf<Serializer>::type, NoEncoder>;

        size_t PendingFrameCount() const {
            if constexpr (kEncodesDirect)
                return pending_bytes_.size();
            else
                return pending_frames_.size();
        }

        std::string TakeByteBuffer() {
            if constexpr (kSinkTakesFrames) {
                if (byte_buffers_.empty())
                    sink_.ReclaimFrameBuffers(byte_buffers_);
            }
            if (byte_buffers_.empty())
                return {};
            std::string buffer = std::move(byte_buffers_.back());
            byte_buffers_.pop_back();
            return buffer;
        }

        SinkPolicy sink_;
        ChunkingPolicy chunker_;

        VTX::SchemaRegistry registry_;
        const SchemaSanitizerRegistry* sanitizer_;
        std::vector<std::unique_ptr<FrameType>> pending_frames_;
        [[no_unique_address]] Encoder encoder_;  ///< the direct path's encoder and its buffers
        std::vector<std::string> pending_bytes_; ///< the open chunk's frames, serialized
        std::vector<std::string> byte_buffers_;  ///< a written chunk's buffers, refilled
        VTX::GameTime::VTXGameTimes timer_;
        size_t current_chunk_bytes_ = 0;
        int32_t total_frames_ = 0;
        int32_t chunks_flushed_ = 0;

        FrameAccessor frame_accessor_ = {};
        std::shared_ptr<IFramePostProcessor> post_processor_;

        bool retain_snapshot_ = false;
        VTX::Frame last_finalized_;
        bool has_last_finalized_ = false;
    };
} // namespace VTX
