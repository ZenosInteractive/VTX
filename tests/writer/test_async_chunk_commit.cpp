// ChunkedFileSink::Config::async_chunk_commit: a closed chunk is compressed, written,
// fsync'd, indexed and journal-committed off the recording thread.
//
// Covers: the file is byte-identical to a synchronous one; recording carries on while
// a chunk commits and waits only once max_pending_chunks are in flight; a FlatBuffers
// chunk serializes and a Protobuf one is assembled on a sink thread, and the Protobuf
// frames' buffers come back to the writer afterwards; a commit error
// surfaces on a later call and leaves a repairable file; a writer dropped without
// Stop() still commits the chunks it handed off; the facade passes the option through.
//
// A perf observer holds the committer: OnDiskWrite runs on the committer thread for a
// chunk's writes, so blocking (or throwing) there freezes (or fails) the commit at a
// known point without timing guesses.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "vtx_schema_generated.h" // complete fbsvtx/cppvtx types before the policy headers
#include "vtx_schema.pb.h"

#include "vtx/common/vtx_types.h"
#include "vtx/reader/core/vtx_reader_facade.h"
#include "vtx/transform/vtx_replay_recovery.h"
#include "vtx/writer/core/vtx_writer_facade.h"
#include "vtx/writer/core/writer.h"
#include "vtx/writer/policies/formatters/flatbuffers_vtx_policy.h"
#include "vtx/writer/policies/formatters/protobuff_vtx_policy.h"
#include "vtx/writer/policies/sinks/file_sink.h"
#include "vtx/writer/policies/sinks/recovery_journal.h"

#include "util/test_fixtures.h"

namespace {

    using namespace std::chrono_literals;

    template <typename Policy>
    using WriterFor = VTX::ReplayWriter<VTX::ChunkedFileSink<Policy>>;

    struct SinkOptions {
        bool async = false;
        uint32_t max_pending = 1;
        VTX::IFileSinkPerfObserver* observer = nullptr;
    };

    template <typename Policy>
    std::unique_ptr<WriterFor<Policy>> MakeWriter(const std::string& path, int32_t chunk_frames, const SinkOptions& o) {
        typename WriterFor<Policy>::Config cfg;
        cfg.sink_config.filename = path;
        cfg.sink_config.header_config.replay_name = "AsyncChunkCommit";
        cfg.sink_config.durable_writes = false; // fflush only: same bytes, much faster
        cfg.sink_config.async_chunk_commit = o.async;
        cfg.sink_config.max_pending_chunks = o.max_pending;
        cfg.sink_config.perf_observer = o.observer;
        cfg.schema_json_path = VtxTest::FixturePath("test_schema.json");
        cfg.default_fps = 60.0f;
        cfg.chunker_config.max_frames = chunk_frames;
        return std::make_unique<WriterFor<Policy>>(cfg);
    }

    // ~1 KB of text per frame, so a chunk clears the compression floor and zstd runs.
    VTX::Frame BuildFrame(int i) {
        VTX::Frame f;
        auto& bucket = f.CreateBucket("entity");
        VTX::PropertyContainer pc;
        pc.entity_type_id = 0; // Player
        pc.string_properties = {"player_0", std::string(1024, static_cast<char>('a' + i % 26))};
        pc.int32_properties = {1, i, 0};
        pc.float_properties = {100.0f, 50.0f};
        bucket.unique_ids.push_back("player_0");
        bucket.entities.push_back(std::move(pc));
        return f;
    }

    VTX::GameTime::GameTimeRegister TimeFor(int i) {
        VTX::GameTime::GameTimeRegister t;
        t.game_time = float(i) / 60.0f;
        t.created_utc_time = 4'000'000'000'000 + int64_t(i + 1) * 166'667; // fixed: the footer stores it
        return t;
    }

    template <typename Writer>
    void RecordRange(Writer& w, int from, int to) {
        for (int i = from; i < to; ++i) {
            auto frame = BuildFrame(i);
            const auto res = w.TryRecordFrame(frame, TimeFor(i));
            ASSERT_TRUE(res.written) << "frame " << i << ": " << res.error.message;
        }
    }

    // Blocks (or throws in) OnDiskWrite on every thread but the one that made it -- i.e.
    // on the committer, for a chunk's writes; the header and footer writes run on the
    // test thread and pass.
    class CommitterGate : public VTX::IFileSinkPerfObserver {
    public:
        explicit CommitterGate(bool throw_instead = false)
            : owner_(std::this_thread::get_id())
            , throw_(throw_instead) {}

        void OnSerialize(std::chrono::microseconds) override {}
        void OnCompress(std::chrono::microseconds) override {}
        void OnDiskWrite(std::chrono::microseconds) override {
            if (std::this_thread::get_id() == owner_)
                return;
            if (throw_)
                throw std::runtime_error("injected chunk write failure");
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return open_; });
        }

        void Open() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                open_ = true;
            }
            cv_.notify_all();
        }

    private:
        std::thread::id owner_;
        bool throw_;
        std::mutex mutex_;
        std::condition_variable cv_;
        bool open_ = false;
    };

    // Opens the gate when it goes out of scope, so a failed assertion can never leave the
    // committer (and the writer's destructor waiting on it) blocked.
    struct OpenOnExit {
        CommitterGate& gate;
        ~OpenOnExit() { gate.Open(); }
    };

    // The header embeds a second-granularity timestamp (and is compressed), so two files
    // are only comparable as a whole when both were recorded in the same second.
    std::vector<std::byte> HeaderRegion(const std::vector<std::byte>& bytes) {
        if (bytes.size() < 8)
            return {};
        uint32_t header_size = 0;
        std::memcpy(&header_size, bytes.data() + 4, sizeof(header_size));
        const size_t end = size_t {8} + header_size;
        if (end > bytes.size())
            return {};
        return std::vector<std::byte>(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(end));
    }

    template <typename Policy>
    void ExpectByteIdenticalToSync(const std::string& prefix, uint32_t max_pending) {
        constexpr int kFrames = 41; // 10 full chunks of 4 + a trailing 1-frame chunk
        const std::string sync_path = VtxTest::OutputPath(prefix + "_sync.vtx");
        const std::string async_path = VtxTest::OutputPath(prefix + "_async.vtx");

        bool same_second = false;
        for (int attempt = 0; attempt < 8 && !same_second; ++attempt) {
            {
                auto w = MakeWriter<Policy>(sync_path, 4, {});
                RecordRange(*w, 0, kFrames);
                if (::testing::Test::HasFatalFailure())
                    return;
                w->Stop();
            }
            {
                auto w = MakeWriter<Policy>(async_path, 4, {/*async=*/true, max_pending});
                RecordRange(*w, 0, kFrames);
                if (::testing::Test::HasFatalFailure())
                    return;
                w->Stop();
            }
            const auto a = HeaderRegion(VtxTest::ReadAllBytes(sync_path));
            const auto b = HeaderRegion(VtxTest::ReadAllBytes(async_path));
            same_second = !a.empty() && a == b;
        }
        ASSERT_TRUE(same_second) << "could not record a same-second sync/async pair in 8 attempts";

        const auto sync_bytes = VtxTest::ReadAllBytes(sync_path);
        const auto async_bytes = VtxTest::ReadAllBytes(async_path);
        ASSERT_FALSE(sync_bytes.empty());
        EXPECT_EQ(async_bytes.size(), sync_bytes.size());
        EXPECT_EQ(async_bytes, sync_bytes);
        EXPECT_FALSE(VTX::ReplayNeedsRecovery(async_path)) << "clean Stop() must remove the journal";

        auto ctx = VTX::OpenReplayFile(async_path);
        ASSERT_TRUE(ctx) << ctx.error;
        EXPECT_EQ(ctx.reader->GetTotalFrames(), kFrames);
        EXPECT_EQ(ctx.reader->GetSeekTable().size(), 11u);
    }

} // namespace

// ---------------------------------------------------------------------------
// Same bytes as the synchronous path
// ---------------------------------------------------------------------------

TEST(AsyncChunkCommit, ByteIdenticalToSync_FlatBuffers) {
    ExpectByteIdenticalToSync<VTX::FlatBuffersVtxPolicy>("async_ident_fb", 1);
}

TEST(AsyncChunkCommit, ByteIdenticalToSync_Protobuf) {
    ExpectByteIdenticalToSync<VTX::ProtobufVtxPolicy>("async_ident_pb", 1);
}

TEST(AsyncChunkCommit, ByteIdenticalToSyncWithParallelCompression) {
    ExpectByteIdenticalToSync<VTX::ProtobufVtxPolicy>("async_ident_pb_q3", 3);
    ExpectByteIdenticalToSync<VTX::FlatBuffersVtxPolicy>("async_ident_fb_q3", 3);
}

// ---------------------------------------------------------------------------
// Recording carries on while a chunk commits
// ---------------------------------------------------------------------------

class AsyncChunkCommitPending : public ::testing::TestWithParam<uint32_t> {};

TEST_P(AsyncChunkCommitPending, RecordingCarriesOnUntilTheLimit) {
    const uint32_t max_pending = GetParam();
    constexpr int kChunk = 4;
    const std::string path = VtxTest::OutputPath("async_pending_" + std::to_string(max_pending) + ".vtx");

    CommitterGate gate;
    auto w = MakeWriter<VTX::ProtobufVtxPolicy>(path, kChunk, {/*async=*/true, max_pending, &gate});
    std::future<void> free_run;
    std::future<void> blocked;
    OpenOnExit open_on_exit {gate};

    // The committer is stuck on chunk 0. Chunks 1..max_pending-1 hand off without
    // waiting, and the next chunk fills: (max_pending + 1) chunks' worth of frames.
    const int free_frames = kChunk * static_cast<int>(max_pending + 1);
    free_run = std::async(std::launch::async, [&] { RecordRange(*w, 0, free_frames); });
    ASSERT_EQ(free_run.wait_for(10s), std::future_status::ready)
        << "recording waited for a chunk commit before " << max_pending << " chunks were pending";
    free_run.get();

    // The next frame closes one chunk too many: it waits for the oldest to commit.
    blocked = std::async(std::launch::async, [&] { RecordRange(*w, free_frames, free_frames + 1); });
    EXPECT_EQ(blocked.wait_for(300ms), std::future_status::timeout)
        << "a hand-off beyond max_pending_chunks did not wait";

    gate.Open();
    ASSERT_EQ(blocked.wait_for(10s), std::future_status::ready);
    blocked.get();

    w->Stop();
    w.reset();

    auto ctx = VTX::OpenReplayFile(path);
    ASSERT_TRUE(ctx) << ctx.error;
    EXPECT_EQ(ctx.reader->GetTotalFrames(), free_frames + 1);
    for (int i : {0, free_frames / 2, free_frames}) {
        const VTX::Frame* f = ctx.reader->GetFrameSync(i);
        ASSERT_NE(f, nullptr) << "frame " << i;
        EXPECT_EQ(f->GetBuckets()[0].entities[0].int32_properties[1], i);
    }
}

INSTANTIATE_TEST_SUITE_P(MaxPending, AsyncChunkCommitPending, ::testing::Values(1u, 2u));

// ---------------------------------------------------------------------------
// Where a chunk is serialized
// ---------------------------------------------------------------------------

// Counts OnSerialize calls on the thread that made it (the recording thread) and off it.
struct SerializeThreads : VTX::IFileSinkPerfObserver {
    void OnSerialize(std::chrono::microseconds) override {
        (std::this_thread::get_id() == owner ? on_owner : off_owner).fetch_add(1);
    }
    void OnCompress(std::chrono::microseconds) override {}
    void OnDiskWrite(std::chrono::microseconds) override {}
    std::thread::id owner = std::this_thread::get_id();
    std::atomic<int> on_owner {0};
    std::atomic<int> off_owner {0};
};

TEST(AsyncChunkCommit, FlatBuffersChunksSerializeOffTheRecordingThread) {
    SerializeThreads seen;
    {
        auto w = MakeWriter<VTX::FlatBuffersVtxPolicy>(VtxTest::OutputPath("async_serialize_fb.vtx"), 4,
                                                       {/*async=*/true, 2, &seen});
        RecordRange(*w, 0, 12); // chunks 0 and 1 handed off while recording, chunk 2 by Stop
        ASSERT_FALSE(::testing::Test::HasFatalFailure());
        w->Stop();
    }
    EXPECT_EQ(seen.off_owner.load(), 3) << "every chunk serializes on a sink thread";
    EXPECT_EQ(seen.on_owner.load(), 2) << "only the header and the footer serialize on the recording thread";
}

TEST(AsyncChunkCommit, ProtobufChunksAssembleOffTheRecordingThread) {
    // The direct path's frames are already serialized; the sink takes their buffers
    // (TakeSerializedChunk), so assembling the chunk moves off the recording thread too.
    SerializeThreads seen;
    {
        auto w = MakeWriter<VTX::ProtobufVtxPolicy>(VtxTest::OutputPath("async_serialize_pb.vtx"), 4,
                                                    {/*async=*/true, 2, &seen});
        RecordRange(*w, 0, 12);
        ASSERT_FALSE(::testing::Test::HasFatalFailure());
        w->Stop();
    }
    EXPECT_EQ(seen.off_owner.load(), 3) << "every chunk is assembled on a sink thread";
    EXPECT_EQ(seen.on_owner.load(), 2) << "only the header and the footer serialize on the recording thread";
}

// TakeSerializedChunk hands a chunk's frame buffers back once the chunk is assembled -- emptied,
// capacity kept -- so the writer keeps encoding into reused buffers; with async commit off they
// are back by the time the call returns.
class TakenBuffers : public ::testing::TestWithParam<bool> {};

TEST_P(TakenBuffers, ComeBackEmptyWithTheirCapacity) {
    const bool async = GetParam();
    using Sink = VTX::ChunkedFileSink<VTX::ProtobufVtxPolicy>;
    Sink::Config cfg;
    cfg.filename = VtxTest::OutputPath(async ? "taken_buffers_async.vtx" : "taken_buffers_sync.vtx");
    cfg.durable_writes = false;
    cfg.enable_recovery_journal = false;
    cfg.async_chunk_commit = async;
    Sink sink(cfg);

    constexpr size_t kFrames = 5;
    constexpr size_t kBytes = 64 * 1024;
    std::vector<std::string> frames(kFrames, std::string(kBytes, 'x'));
    sink.TakeSerializedChunk(std::move(frames), {}, 0, static_cast<int32_t>(kFrames));
    EXPECT_TRUE(frames.empty()) << "the caller's vector is handed over";

    std::vector<std::string> back;
    if (!async)
        sink.ReclaimFrameBuffers(back);
    for (const auto deadline = std::chrono::steady_clock::now() + 10s;
         back.size() < kFrames && std::chrono::steady_clock::now() < deadline;) {
        sink.ReclaimFrameBuffers(back);
        std::this_thread::yield();
    }
    ASSERT_EQ(back.size(), kFrames);
    for (const auto& buffer : back) {
        EXPECT_TRUE(buffer.empty());
        EXPECT_GE(buffer.capacity(), kBytes);
    }

    std::vector<std::string> again;
    sink.ReclaimFrameBuffers(again);
    EXPECT_TRUE(again.empty()) << "each buffer comes back once";

    EXPECT_NO_THROW(sink.Close(VTX::SessionFooter {}));
}

INSTANTIATE_TEST_SUITE_P(AsyncCommit, TakenBuffers, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& p) { return p.param ? "Async" : "Sync"; });

// ---------------------------------------------------------------------------
// A commit error surfaces on a later call
// ---------------------------------------------------------------------------

TEST(AsyncChunkCommit, CommitErrorSurfacesOnALaterCall) {
    const std::string path = VtxTest::OutputPath("async_commit_error.vtx");
    CommitterGate failing(/*throw_instead=*/true);
    {
        auto w = MakeWriter<VTX::FlatBuffersVtxPolicy>(path, 4, {/*async=*/true, 1, &failing});

        // Frame 4 hands chunk 0 off; its write throws on the committer.
        RecordRange(*w, 0, 5);
        ASSERT_FALSE(::testing::Test::HasFatalFailure());

        bool threw = false;
        std::string what;
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        for (int i = 5; !threw && std::chrono::steady_clock::now() < deadline; ++i) {
            auto frame = BuildFrame(i);
            try {
                (void)w->TryRecordFrame(frame, TimeFor(i));
            } catch (const std::runtime_error& e) {
                threw = true;
                what = e.what();
            }
        }
        ASSERT_TRUE(threw) << "the commit error never reached the recording thread";
        EXPECT_EQ(what, "injected chunk write failure");

        // Latched: Stop() rethrows it and writes no footer.
        EXPECT_THROW(w->Stop(), std::runtime_error);
        // Destroying the writer must neither hang nor throw.
    }

    // The journal was left behind; repair rebuilds the frames it holds.
    ASSERT_TRUE(VTX::ReplayNeedsRecovery(path));
    const auto rr = VTX::RepairReplayFile(path);
    ASSERT_TRUE(rr.ok()) << rr.error;
    EXPECT_GE(rr.recovered_frames, 5);
}

// ---------------------------------------------------------------------------
// Dropped without Stop(): handed-off chunks still commit, the file repairs
// ---------------------------------------------------------------------------

TEST(AsyncChunkCommit, DroppedWriterCommitsHandedOffChunks) {
    const std::string path = VtxTest::OutputPath("async_dropped.vtx");
    {
        auto w = MakeWriter<VTX::ProtobufVtxPolicy>(path, 3, {/*async=*/true, 2});
        RecordRange(*w, 0, 10); // 3 chunks handed off + 1 frame pending (journaled)
        // dropped: no Stop(), no footer
    }
    ASSERT_TRUE(VTX::ReplayNeedsRecovery(path));
    const auto journal = VTX::RecoveryJournal::ReadValid(VTX::RecoveryJournal::PathFor(path));
    EXPECT_EQ(journal.chunks.size(), 3u) << "every handed-off chunk must be committed before the sink goes";

    const auto rr = VTX::RepairReplayFile(path);
    ASSERT_TRUE(rr.ok()) << rr.error;
    EXPECT_EQ(rr.recovered_frames, 10);

    auto ctx = VTX::OpenReplayFile(path);
    ASSERT_TRUE(ctx) << ctx.error;
    ASSERT_EQ(ctx.reader->GetTotalFrames(), 10);
    for (int i = 0; i < 10; ++i) {
        const VTX::Frame* f = ctx.reader->GetFrameSync(i);
        ASSERT_NE(f, nullptr) << "frame " << i;
        EXPECT_EQ(f->GetBuckets()[0].entities[0].int32_properties[1], i);
    }
}

// ---------------------------------------------------------------------------
// Facade pass-through
// ---------------------------------------------------------------------------

TEST(AsyncChunkCommit, FacadeOptionWritesAReadableFile) {
    VTX::WriterFacadeConfig cfg;
    cfg.output_filepath = VtxTest::OutputPath("async_facade.vtx");
    cfg.schema_json_path = VtxTest::FixturePath("test_schema.json");
    cfg.replay_name = "AsyncFacade";
    cfg.chunk_max_frames = 5;
    cfg.async_chunk_commit = true;
    cfg.max_pending_chunks = 2;

    for (auto factory : {&VTX::CreateFlatBuffersWriterFacade, &VTX::CreateProtobufWriterFacade}) {
        {
            auto writer = factory(cfg);
            ASSERT_TRUE(writer);
            for (int i = 0; i < 23; ++i) {
                auto frame = BuildFrame(i);
                writer->RecordFrame(frame, TimeFor(i));
            }
            writer->Stop();
        }
        auto ctx = VTX::OpenReplayFile(cfg.output_filepath);
        ASSERT_TRUE(ctx) << ctx.error;
        EXPECT_EQ(ctx.reader->GetTotalFrames(), 23);
        EXPECT_EQ(ctx.reader->GetSeekTable().size(), 5u);
    }
}
