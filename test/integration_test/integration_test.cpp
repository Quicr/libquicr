// SPDX-FileCopyrightText: Copyright (c) 2025 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "integration_test_support.h"
#include "picoquic_connection.h"
#include "quicr/config.h"
#include "quicr/handlers/fetch_track_handler.h"
#include "quicr/handlers/forwarding_subscribe_track_handler.h"
#include "quicr/handlers/publish_namespace_handler.h"
#include "quicr/handlers/subscribe_namespace_handler.h"
#include "quicr/handlers/subscribe_track_handler.h"
#include "quicr/log.h"
#include "quicr/session.h"
#include "quicr/session_manager.h"
#include "quicr/utilities/defer.h"
#include "test_client.h"
#include "test_server.h"
#include <picoquic_internal.h>

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace quicr;
using namespace quicr_test;

constexpr std::uint64_t kMetricsTestIntervalMs = 250;
constexpr auto kMetricsTestTimeout = std::chrono::seconds(2);

class TestLogger final : public Logger
{
  public:
    TestLogger() {}

    void SetLevel(Level level) override
    {
        std::lock_guard _(mutex_);
        min_level_ = level;
    }

    bool ShouldLog(Level level) const noexcept override
    {
        std::lock_guard _(mutex_);
        return static_cast<int>(level) >= static_cast<int>(min_level_) && Logger::ShouldLog(level);
    }

    void Log(Level level, std::string_view message, std::source_location location) override
    {
        std::lock_guard _(mutex_);
        std::cerr << quicr::format(
                       "[{}] [{}] [{}:{}] {}",
                       quicr::format("{:%F %T}",
                                     std::chrono::floor<std::chrono::microseconds>(std::chrono::system_clock::now())),
                       ToColourString(level),
                       std::filesystem::path(location.file_name()).filename().string(),
                       location.line(),
                       message)
                  << std::endl;
    }

  private:
    std::string ToColourString(Level level) const
    {
        int colour = 0;

        switch (level) {
            case Level::Trace:
                [[fallthrough]];
            case Level::Debug:
                colour = 36;
                break;
            case Level::Info:
                colour = 32;
                break;
            case Level::Warn:
                colour = 33;
                break;
            case Level::Error:
                colour = 31;
                break;
            case Level::Critical:
                colour = 41;
                break;
            default:
                break;
        }

        return quicr::format("\033[{}m{}\033[0m", colour, std::string_view(level));
    }

  private:
    mutable std::mutex mutex_;

    Level min_level_;
};

static SessionManager
MakeTestSessionManager()
{
    static auto logger = std::make_shared<TestLogger>();
    return SessionManager(logger);
}

/// @brief Get test timeout from environment or use default
/// @details Set LIBQUICR_TEST_TIMEOUT_MS environment variable to override (useful for CI)
static std::chrono::milliseconds
GetTestTimeout()
{
    const char* env_timeout = std::getenv("LIBQUICR_TEST_TIMEOUT_MS");
    if (env_timeout != nullptr) {
        try {
            return std::chrono::milliseconds(std::stoi(env_timeout));
        } catch (...) {
            // Fall through to default
        }
    }
    return std::chrono::milliseconds(5000);
}

/// @brief Get negative test timeout (full wait).
static std::chrono::milliseconds
GetTestNegativeTimeout()
{
    const char* env_timeout = std::getenv("LIBQUICR_TEST_NEGATIVE_TIMEOUT_MS");
    if (env_timeout != nullptr) {
        try {
            return std::chrono::milliseconds(std::stoi(env_timeout));
        } catch (...) {
            // Fall through to default
        }
    }
    return std::chrono::milliseconds(300);
}

// Full test timeout.
static const std::chrono::milliseconds kDefaultTimeout = GetTestTimeout();
// Missing message timeout.
static const std::chrono::milliseconds kNegativeTimeout(GetTestNegativeTimeout());
// Use this to intentionally supress periodic cleanup.
static constexpr std::uint64_t kStreamSweepDisabledMs = 60'000;

/// @brief Wait for a condition to become true with polling
/// @param predicate Function returning true when condition is met
/// @param timeout Maximum time to wait
/// @param poll_interval How often to check the condition
/// @return true if condition was met, false if timeout
template<typename Predicate>
bool
WaitFor(Predicate predicate,
        std::chrono::milliseconds timeout = kDefaultTimeout,
        std::chrono::milliseconds poll_interval = std::chrono::milliseconds(10))
{
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start) < timeout) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(poll_interval);
    }
    return predicate(); // Final check
}

static void
CheckSampledMetric(const MinMaxAvg& metric)
{
    REQUIRE_GT(metric.value_count, 0);
    CHECK_LE(metric.min, metric.avg);
    CHECK_LE(metric.avg, metric.max);
    CHECK_EQ(metric.avg, metric.value_sum / metric.value_count);
}

class CallbackPublishTrackHandler final : public PublishTrackHandler
{
  public:
    using StatusCallback = std::function<void(Status)>;

    CallbackPublishTrackHandler(const FullTrackName& ftn,
                                const uint8_t priority,
                                const uint32_t ttl,
                                const StatusCallback on_status,
                                const bool support_dynamic_groups = true)
      : PublishTrackHandler(ftn, TrackMode::kStream, priority, priority, ttl, std::nullopt, { 0, 0 })
      , on_status_(std::move(on_status))
    {
        support_new_group_request_ = support_dynamic_groups;
    }

    void StatusChanged(const Status status) override
    {
        if (on_status_) {
            on_status_(status);
        }
    }

    void SetMetricsPromise(std::promise<PublishTrackMetrics> promise)
    {
        std::lock_guard lock(metrics_mutex_);
        metrics_promise_ = std::move(promise);
    }

    /// @returns Objects dequeued for sending across every sample so far, since each sample carries only its own
    /// period's.
    std::uint64_t ObjectsDequeued()
    {
        std::lock_guard lock(metrics_mutex_);
        return objects_dequeued_;
    }

    /// @returns The most recent sample, if there has been one.
    std::optional<PublishTrackMetrics> LatestMetrics()
    {
        std::lock_guard lock(metrics_mutex_);
        return latest_metrics_;
    }

    void MetricsSampled(const PublishTrackMetrics& metrics) override
    {
        std::lock_guard lock(metrics_mutex_);
        objects_dequeued_ += metrics.quic.tx_object_duration_us.value_count;
        latest_metrics_ = metrics;
        if (metrics_promise_.has_value()) {
            metrics_promise_->set_value(metrics);
            metrics_promise_.reset();
        }
    }

  private:
    const StatusCallback on_status_;
    std::mutex metrics_mutex_;
    std::optional<std::promise<PublishTrackMetrics>> metrics_promise_;
    std::uint64_t objects_dequeued_{ 0 };
    std::optional<PublishTrackMetrics> latest_metrics_;
};

class SetupBeforeReadyDelegate final : public Connection::Delegate
{
  public:
    explicit SetupBeforeReadyDelegate(std::shared_ptr<Connection::Delegate> delegate)
      : delegate_(std::move(delegate))
    {
    }

    void OnConnectionStatus(const std::shared_ptr<Connection>& connection, Connection::Status status) override
    {
        if (status == Connection::Status::kReady && !first_stream_received_) {
            ready_pending_ = true;
            return;
        }
        delegate_->OnConnectionStatus(connection, status);
    }

    void OnRecvDgram(const std::shared_ptr<Connection>& connection) override { delegate_->OnRecvDgram(connection); }

    bool OnRecvStream(const std::shared_ptr<Stream>& stream) override
    {
        first_stream_received_ = true;
        const bool more_data = delegate_->OnRecvStream(stream);
        if (std::exchange(ready_pending_, false)) {
            delegate_->OnConnectionStatus(stream->GetConnection(), Connection::Status::kReady);
        }
        return more_data;
    }

    void OnStreamClosed(const std::shared_ptr<Stream>& stream, StreamClosedFlag flag) override
    {
        delegate_->OnStreamClosed(stream, flag);
    }

    void OnConnectionMetricsSampled(const std::shared_ptr<Connection>& connection,
                                    const MetricsTimeStamp sample_time,
                                    const QuicConnectionMetrics& metrics) override
    {
        delegate_->OnConnectionMetricsSampled(connection, sample_time, metrics);
    }

  private:
    std::shared_ptr<Connection::Delegate> delegate_;
    bool first_stream_received_{ false };
    bool ready_pending_{ false };
};

class TestPublishNamespaceHandler : public PublishNamespaceHandler
{
  public:
    static auto Create(const TrackNamespace& prefix)
    {
        return std::shared_ptr<TestPublishNamespaceHandler>(new TestPublishNamespaceHandler(prefix));
    }

  private:
    explicit TestPublishNamespaceHandler(const TrackNamespace& prefix)
      : PublishNamespaceHandler(prefix)
    {
    }
};

class TestSubscribeNamespaceHandler : public SubscribeNamespaceHandler
{
  public:
    static auto Create(const TrackNamespace& prefix)
    {
        return std::shared_ptr<TestSubscribeNamespaceHandler>(new TestSubscribeNamespaceHandler(prefix));
    }

    std::future<TrackNamespace> NamespaceFuture() { return namespace_received_.get_future(); }
    std::future<TrackNamespace> NamespaceDoneFuture() { return namespace_done_received_.get_future(); }

  private:
    explicit TestSubscribeNamespaceHandler(const TrackNamespace& prefix)
      : SubscribeNamespaceHandler(prefix, Mode::kNamespaces)
    {
    }

    void NamespaceReceived(const TrackNamespace& suffix) override
    {
        namespace_received_.set_value(ExpandSuffix(suffix));
    }

    void NamespaceDoneReceived(const TrackNamespace& suffix) override
    {
        namespace_done_received_.set_value(ExpandSuffix(suffix));
    }

    std::promise<TrackNamespace> namespace_received_;
    std::promise<TrackNamespace> namespace_done_received_;
};

static std::shared_ptr<TestServer>
MakeTestServer(quicr::SessionManager& session_mgr,
               bool enable_qmux = false,
               const std::optional<std::string>& qlog_path = std::nullopt,
               std::optional<std::size_t> max_connections = std::nullopt,
               std::optional<std::uint64_t> initial_max_stream_data = std::nullopt,
               std::optional<std::uint64_t> metrics_sample_ms = std::nullopt,
               std::optional<std::uint16_t> server_port = std::nullopt)
{
    // Run the server.
    auto server_config = MakeTestServerConfig(server_port, enable_qmux);
    if (qlog_path.has_value()) {
        server_config.transport_config.quic_qlog_path = *qlog_path;
    }
    if (max_connections.has_value()) {
        server_config.transport_config.max_connections = *max_connections;
    }
    if (initial_max_stream_data.has_value()) {
        server_config.transport_config.initial_max_stream_data = *initial_max_stream_data;
    }
    if (metrics_sample_ms.has_value()) {
        server_config.transport_config.metrics_sample_ms = *metrics_sample_ms;
    }

    // The same callbacks instance is used by every session accepted on this listening
    // transport, so relaying between two different client connections (e.g. a publisher and
    // a subscriber on separate connections) works the same way a real relay would.
    auto server = TestServer::Create();

    session_mgr.AddTransport(server_config, server);

    return server;
}

auto
MakeTestClient(quicr::SessionManager& session_mgr,
               const bool connect = true,
               const std::optional<std::string>& qlog_path = std::nullopt,
               const std::string& protocol_scheme = "moq",
               const std::optional<std::uint64_t> metrics_sample_ms = std::nullopt,
               std::shared_ptr<TestClient> callbacks = TestClient::Create(),
               std::optional<std::uint16_t> server_port = std::nullopt,
               std::optional<std::size_t> max_connections = std::nullopt)
{
    // Connect a client.
    auto client_config = MakeTestClientConfig(protocol_scheme, kIp, server_port.value_or(GetTestPort()));
    if (metrics_sample_ms.has_value()) {
        client_config.transport_config.metrics_sample_ms = *metrics_sample_ms;
    }
    if (max_connections.has_value()) {
        client_config.transport_config.max_connections = *max_connections;
    }
    if (qlog_path.has_value()) {
        client_config.transport_config.quic_qlog_path = *qlog_path;
    }

    auto w_session = session_mgr.AddTransport(client_config, callbacks);
    auto session = w_session.lock();
    REQUIRE(session != nullptr);
    if (connect) {
        // Wait for client to be connected instead of fixed sleep
        const bool connected = WaitFor([&session]() {
            const auto status = session->GetStatus();
            return status == Session::Status::kReady || status == Session::Status::kNotConnected;
        });
        CHECK(connected);
    }

    return std::make_pair(session, callbacks);
}

static std::set<std::uint64_t>
GetOpenRequestStreamIds(const std::shared_ptr<Session>& session)
{
    const auto connection = std::static_pointer_cast<PicoQuicConnection>(session->GetDefaultConnection());
    std::set<std::uint64_t> stream_ids;
    for (const auto& stream : connection->GetStreams()) {
        if (stream->IsBidirectional() && stream->IsOpen()) {
            stream_ids.insert(stream->GetStreamId());
        }
    }
    return stream_ids;
}

// Check the request stream (assuming the first bidir stream) gets closed and cleaned, returning its ID.
static std::uint64_t
RequireRequestStreamClosed(const std::shared_ptr<Session>& session,
                           const std::shared_ptr<TestClient>& callbacks,
                           const std::shared_ptr<TestServer>& server)
{
    std::optional<std::uint64_t> request_stream_id;
    REQUIRE(WaitFor([&] {
        for (const auto& [stream_id, flags] : callbacks->GetStreamClosures()) {
            if ((stream_id & 0x2) == 0 &&
                (flags.contains(StreamClosedFlag::kFin) || flags.contains(StreamClosedFlag::kReset))) {
                request_stream_id = stream_id;
                return true;
            }
        }
        return false;
    }));
    CAPTURE(*request_stream_id);
    REQUIRE(WaitFor([&] { return server->WasStreamReset(*request_stream_id).has_value(); }));
    const auto connection = std::static_pointer_cast<PicoQuicConnection>(session->GetDefaultConnection());
    CHECK(WaitFor([&] { return connection->GetStream(*request_stream_id) == nullptr; }));

    // Each direction ends exactly one way.
    const auto ended_both_ways = [](const std::set<StreamClosedFlag>& flags) {
        return flags.contains(StreamClosedFlag::kFin) && flags.contains(StreamClosedFlag::kReset);
    };
    CHECK_FALSE(ended_both_ways(*callbacks->CheckStreamState(*request_stream_id)));
    CHECK_FALSE(ended_both_ways(*server->CheckStreamState(*request_stream_id)));
    return *request_stream_id;
}

/// @brief Test subscribe handler that tracks received objects and exposes stream state
class TestSubscribeHandler : public SubscribeTrackHandler
{
  public:
    /// @brief Information about a received object
    struct ReceivedObject
    {
        uint64_t group_id;
        uint64_t subgroup_id;
        uint64_t object_id;
        ObjectStatus status;
        std::optional<std::uint8_t> priority;
        std::optional<TrackMode> track_mode;
        std::vector<uint8_t> data;
        std::optional<Extensions> extensions;
        std::optional<messages::StreamHeaderProperties> stream_mode;
    };

    static std::shared_ptr<TestSubscribeHandler> Create(const FullTrackName& full_track_name,
                                                        std::uint8_t priority,
                                                        std::optional<messages::GroupOrder> group_order,
                                                        const messages::Filter& filter = std::monostate{},
                                                        const std::optional<JoiningFetch>& joining_fetch = std::nullopt)
    {
        return std::shared_ptr<TestSubscribeHandler>(
          new TestSubscribeHandler(full_track_name, priority, group_order, filter, joining_fetch));
    }

    /// @brief Get all received objects
    std::vector<ReceivedObject> GetReceivedObjects() const
    {
        std::lock_guard lock(mutex_);
        return received_objects_;
    }

    /// @brief Get number of received objects
    std::size_t GetReceivedCount() const
    {
        std::lock_guard lock(mutex_);
        return received_objects_.size();
    }

    /// @brief Get number of subgroups started but not yet ended, observed through callbacks
    std::size_t GetActiveSubgroupCount() const noexcept { return active_subgroup_count_; }

    // Did we get a REQUEST_ERROR?
    bool RequestErrorReceived() const
    {
        std::lock_guard lock(mutex_);
        return request_error_.has_value();
    }

    std::optional<ErrorCode> GetRequestError() const
    {
        std::lock_guard lock(mutex_);
        return request_error_;
    }

    std::uint64_t RequestUpdateOks() const noexcept { return request_update_oks_; }

    /// @brief Set a promise to be fulfilled when a specific object count is reached
    void SetObjectCountPromise(std::size_t target_count, std::promise<void> promise)
    {
        std::lock_guard lock(mutex_);
        target_object_count_ = target_count;
        object_count_promise_ = std::move(promise);
    }

    void SetMetricsPromise(std::promise<SubscribeTrackMetrics> promise)
    {
        std::lock_guard lock(mutex_);
        metrics_promise_ = std::move(promise);
    }

  protected:
    TestSubscribeHandler(const FullTrackName& full_track_name,
                         std::uint8_t priority,
                         std::optional<messages::GroupOrder> group_order,
                         const messages::Filter& filter,
                         const std::optional<JoiningFetch>& joining_fetch)
      : SubscribeTrackHandler(full_track_name, priority, group_order, filter, joining_fetch)
    {
    }

    void ObjectReceived(const ObjectHeaders& object_headers,
                        BytesSpan data,
                        std::optional<messages::StreamHeaderProperties> stream_mode) override
    {
        // Only the object a subgroup starts with reports how the subgroup is framed.
        if (stream_mode.has_value()) {
            ++active_subgroup_count_;
        }

        std::lock_guard lock(mutex_);
        if (!data.empty()) {
            received_objects_.push_back({ .group_id = object_headers.group_id,
                                          .subgroup_id = object_headers.subgroup_id,
                                          .object_id = object_headers.object_id,
                                          .status = object_headers.status,
                                          .priority = object_headers.priority,
                                          .track_mode = object_headers.track_mode,
                                          .data = std::vector<uint8_t>(data.begin(), data.end()),
                                          .extensions = object_headers.extensions,
                                          .stream_mode = stream_mode });

            // Check if we've reached the target count
            if (object_count_promise_.has_value() && received_objects_.size() >= target_object_count_) {
                object_count_promise_->set_value();
                object_count_promise_.reset();
            }
        }
    }

    void MetricsSampled(const SubscribeTrackMetrics& metrics) override
    {
        std::lock_guard lock(mutex_);
        if (metrics_promise_.has_value()) {
            metrics_promise_->set_value(metrics);
            metrics_promise_.reset();
        }
    }

    void RequestError(ErrorCode error_code, std::string) override
    {
        std::lock_guard lock(mutex_);
        request_error_ = error_code;
    }

    void SubgroupEnded(std::uint64_t group_id, std::uint64_t subgroup_id, bool reset) override
    {
        SubscribeTrackHandler::SubgroupEnded(group_id, subgroup_id, reset);
        --active_subgroup_count_;
    }

    void RequestOkReceived(const messages::Parameters& params) override
    {
        SubscribeTrackHandler::RequestOkReceived(params);
        ++request_update_oks_;
    }

  private:
    mutable std::mutex mutex_;
    std::vector<ReceivedObject> received_objects_;
    std::optional<ErrorCode> request_error_;
    std::size_t target_object_count_{ 0 };
    std::optional<std::promise<void>> object_count_promise_;
    std::optional<std::promise<SubscribeTrackMetrics>> metrics_promise_;
    std::atomic<std::uint64_t> request_update_oks_{ 0 };
    std::atomic<std::size_t> active_subgroup_count_{ 0 };
};

class CloseOrderingSubscribeHandler final : public TestSubscribeHandler
{
  public:
    static std::shared_ptr<CloseOrderingSubscribeHandler> Create(const FullTrackName& full_track_name)
    {
        return std::shared_ptr<CloseOrderingSubscribeHandler>(new CloseOrderingSubscribeHandler(full_track_name));
    }

    std::size_t GetReceivedCountAtClose() const { return received_count_at_close_; }

    static constexpr std::size_t kNotClosed = std::numeric_limits<std::size_t>::max();

  protected:
    explicit CloseOrderingSubscribeHandler(const FullTrackName& full_track_name)
      : TestSubscribeHandler(full_track_name, 3, std::nullopt, std::monostate{}, std::nullopt)
    {
    }

    void ObjectReceived(const ObjectHeaders& object_headers,
                        BytesSpan data,
                        std::optional<messages::StreamHeaderProperties> stream_mode) override
    {
        if (!delayed_first_object_.exchange(true)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        TestSubscribeHandler::ObjectReceived(object_headers, data, stream_mode);
    }

    void SubgroupEnded(std::uint64_t group_id, std::uint64_t subgroup_id, bool reset) override
    {
        received_count_at_close_ = GetReceivedCount();
        TestSubscribeHandler::SubgroupEnded(group_id, subgroup_id, reset);
    }

  private:
    std::atomic<bool> delayed_first_object_{ false };
    std::atomic<std::size_t> received_count_at_close_{ kNotClosed };
};

/// @brief Subscribe handler taking its track's streams as bytes, the way a relay passing them on does
class TestForwardingSubscribeHandler final : public ForwardingSubscribeTrackHandler
{
  public:
    /// @brief A subgroup as it was handed over, start to end
    struct Subgroup
    {
        std::uint64_t group_id;
        std::uint64_t subgroup_id;
        std::optional<std::uint8_t> priority;
        messages::StreamHeaderProperties properties;
        std::vector<std::uint8_t> bytes;
        bool ended;
        bool reset;
    };

    static std::shared_ptr<TestForwardingSubscribeHandler> Create(const FullTrackName& full_track_name,
                                                                  std::uint8_t priority)
    {
        return std::shared_ptr<TestForwardingSubscribeHandler>(
          new TestForwardingSubscribeHandler(full_track_name, priority));
    }

    std::vector<Subgroup> GetSubgroups() const
    {
        std::lock_guard lock(mutex_);
        return subgroups_;
    }

    std::size_t GetSubgroupCount() const
    {
        std::lock_guard lock(mutex_);
        return subgroups_.size();
    }

    /// @returns Times an object was handed over, which must never happen for a forwarding handler
    std::size_t GetObjectCount() const noexcept { return object_count_; }

  protected:
    TestForwardingSubscribeHandler(const FullTrackName& full_track_name, std::uint8_t priority)
      : ForwardingSubscribeTrackHandler(full_track_name, priority, messages::GroupOrder::kAscending)
    {
    }

    void SubgroupStarted(std::uint64_t group_id,
                         std::uint64_t subgroup_id,
                         std::optional<std::uint8_t> priority,
                         messages::StreamHeaderProperties properties) override
    {
        std::lock_guard lock(mutex_);
        subgroups_.push_back(Subgroup{ group_id, subgroup_id, priority, properties, {}, false, false });
    }

    void StreamBytesForwarded(std::uint64_t group_id, std::uint64_t subgroup_id, Bytes&& data) override
    {
        std::lock_guard lock(mutex_);
        if (auto* subgroup = Find(group_id, subgroup_id)) {
            subgroup->bytes.insert(subgroup->bytes.end(), data.begin(), data.end());
        }
    }

    void SubgroupEnded(std::uint64_t group_id, std::uint64_t subgroup_id, bool reset) override
    {
        std::lock_guard lock(mutex_);
        if (auto* subgroup = Find(group_id, subgroup_id)) {
            subgroup->ended = true;
            subgroup->reset = reset;
        }
    }

    void ObjectReceived(const ObjectHeaders&, BytesSpan, std::optional<messages::StreamHeaderProperties>) override
    {
        ++object_count_;
    }

  private:
    Subgroup* Find(std::uint64_t group_id, std::uint64_t subgroup_id)
    {
        for (auto& subgroup : subgroups_) {
            if (subgroup.group_id == group_id && subgroup.subgroup_id == subgroup_id) {
                return &subgroup;
            }
        }

        return nullptr;
    }

    mutable std::mutex mutex_;
    std::vector<Subgroup> subgroups_;
    std::atomic<std::size_t> object_count_{ 0 };
};

/// @brief Read the objects back out of a subgroup's forwarded bytes, as whatever they are passed to would
static std::vector<std::vector<std::uint8_t>>
DecodeForwardedObjects(const TestForwardingSubscribeHandler::Subgroup& subgroup)
{
    StreamBuffer<std::uint8_t> buffer;
    buffer.Push(std::span<const std::uint8_t>{ subgroup.bytes });

    std::vector<std::vector<std::uint8_t>> payloads;
    while (!buffer.Empty()) {
        messages::StreamSubGroupObject object;
        object.properties.emplace(subgroup.properties);
        if (!(buffer >> object)) {
            break;
        }

        payloads.push_back(std::move(object.payload));
    }

    return payloads;
}

TEST_CASE("Integration - Connection")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, true);

    auto test_connection = [&](const std::string& protocol_scheme) {
        std::promise<SetupAttributes> client_attributes;
        auto client_setup = client_attributes.get_future();
        server->SetSetupReceivedPromise(std::move(client_attributes));
        std::promise<SetupAttributes> recv_attributes;
        auto future = recv_attributes.get_future();
        auto callbacks = TestClient::Create();
        callbacks->SetConnectedPromise(std::move(recv_attributes));
        auto [session, _] =
          MakeTestClient(session_mgr, false, std::nullopt, protocol_scheme, std::nullopt, std::move(callbacks));
        auto status = future.wait_for(kDefaultTimeout);
        REQUIRE(status == std::future_status::ready);
        const auto attributes = future.get();
        CHECK_EQ(attributes.endpoint_id, kServerId);
        REQUIRE(client_setup.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK_EQ(client_setup.get().endpoint_id, "client");
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_connection("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_connection("https");
    }
    SUBCASE("QMUX")
    {
        test_connection("qmux");
    }
}

static void
TestTlsTrustRoots(const std::string& scheme)
{
    enum class Outcome
    {
        kConnects,
        kRejected,
        kInvalidConfig,
    };

    std::string host = kIp;
    std::string server_cert = "server-cert.pem";
    std::string roots = server_cert;
    auto expected = Outcome::kConnects;
    SUBCASE("Trusted IP address") {}
    SUBCASE("Trusted DNS name")
    {
        host = "localhost";
    }
    SUBCASE("Untrusted issuer")
    {
        roots = "other-cert.pem";
        expected = Outcome::kRejected;
    }
    SUBCASE("Wrong IP address")
    {
        server_cert = "wrong-host-cert.pem";
        roots = server_cert;
        expected = Outcome::kRejected;
    }
    SUBCASE("Wrong DNS name")
    {
        host = "localhost";
        server_cert = "wrong-host-cert.pem";
        roots = server_cert;
        expected = Outcome::kRejected;
    }
    SUBCASE("Missing trust file")
    {
        roots = "missing-roots.pem";
        expected = Outcome::kInvalidConfig;
    }
    SUBCASE("Empty trust file")
    {
        roots = "empty-roots.pem";
        expected = Outcome::kInvalidConfig;
    }
    SUBCASE("Malformed trust file")
    {
        roots = "malformed-roots.pem";
        expected = Outcome::kInvalidConfig;
    }

#ifdef QUICR_TEST_NO_CERT_VERIFIER
    // A backend that cannot verify certificates must refuse every trust file.
    expected = Outcome::kInvalidConfig;
#endif

    CAPTURE(scheme);
    CAPTURE(host);
    CAPTURE(roots);
    CAPTURE(server_cert);
    auto session_mgr = MakeTestSessionManager();
    auto server_config = MakeTestServerConfig(std::nullopt, scheme == "qmux");
    server_config.transport_config.tls_cert_filename = server_cert;
    auto server = TestServer::Create();
    std::promise<SetupAttributes> server_setup_promise;
    auto server_setup = server_setup_promise.get_future();
    server->SetSetupReceivedPromise(std::move(server_setup_promise));
    session_mgr.AddTransport(server_config, server);

    auto client_config = MakeTestClientConfig(scheme, host);
    client_config.transport_config.tls_root_trust_filename = roots;
    auto callbacks = TestClient::Create();
    std::promise<SetupAttributes> client_setup_promise;
    auto client_setup = client_setup_promise.get_future();
    callbacks->SetConnectedPromise(std::move(client_setup_promise));

    if (expected == Outcome::kInvalidConfig) {
        CHECK_THROWS_AS(session_mgr.AddTransport(client_config, callbacks), std::runtime_error);
        return;
    }

    auto session = session_mgr.AddTransport(client_config, callbacks).lock();
    if (expected == Outcome::kConnects) {
        REQUIRE(session != nullptr);
        REQUIRE(client_setup.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK_EQ(client_setup.get().endpoint_id, kServerId);
        REQUIRE(server_setup.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK(WaitFor([&] { return session->GetStatus() == Session::Status::kReady; }));
    } else if (scheme != "https") {
        // The failed handshake closes the connection before either peer enters the MoQ session.
        if (session) {
            CHECK(WaitFor([&] { return session->GetStatus() == Session::Status::kNotConnected; }));
        }
        CHECK(client_setup.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
        CHECK(server_setup.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    } else {
        // FIXME: Fix WT failure notifications and we don't have to wait here.
        CHECK(server_setup.wait_for(kNegativeTimeout) == std::future_status::timeout);
        CHECK(client_setup.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
        if (session) {
            CHECK_NE(session->GetStatus(), Session::Status::kReady);
        }
    }
}

TEST_CASE("Integration - TLS trust roots over raw QUIC")
{
    TestTlsTrustRoots("moq");
}

TEST_CASE("Integration - TLS trust roots over WebTransport")
{
    TestTlsTrustRoots("https");
}

TEST_CASE("Integration - TLS trust roots over QMUX")
{
    TestTlsTrustRoots("qmux");
}

TEST_CASE("Integration - TLS trust root on server is rejected")
{
    auto session_mgr = MakeTestSessionManager();
    auto server_config = MakeTestServerConfig();
    server_config.transport_config.tls_root_trust_filename = "server-cert.pem";
    CHECK_THROWS_AS(session_mgr.AddTransport(server_config, TestServer::Create()), std::runtime_error);
}

TEST_CASE("Integration - Server SETUP can arrive before client transport ready")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    std::promise<SetupAttributes> recv_attributes;
    auto setup_received = recv_attributes.get_future();
    auto callbacks = TestClient::Create();
    callbacks->SetConnectedPromise(std::move(recv_attributes));

    ClientConfig config;
    config.endpoint_id = "client";
    config.connect_uri = "moq://" + kIp + ":" + std::to_string(GetTestPort()) + "/relay";
    auto tick_service = quicr::Clock::Create(config.tick_service_sleep_delay_us);
    auto transport = Transport::MakeClientTransport(
      { kIp, GetTestPort(), quicr::WebTransportOptions{ "/relay" } }, config.transport_config, tick_service, nullptr);

    using ClientSession = std::pair<std::shared_ptr<Session>, std::shared_ptr<SetupBeforeReadyDelegate>>;
    std::promise<ClientSession> session_created;
    auto session_future = session_created.get_future();
    transport->OnNewConnection = [&, transport](const std::shared_ptr<Connection>& connection) {
        auto session = Session::Create(config, transport, connection, callbacks, tick_service);
        auto ordered_delegate = std::make_shared<SetupBeforeReadyDelegate>(session);
        connection->SetDelegate(ordered_delegate);
        session_created.set_value({ std::move(session), std::move(ordered_delegate) });
    };

    REQUIRE(transport->Start() != nullptr);
    REQUIRE(session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    auto session_and_delegate = session_future.get();
    const auto& session = session_and_delegate.first;
    transport->OnNewConnection = nullptr;

    REQUIRE(setup_received.wait_for(kDefaultTimeout) == std::future_status::ready);
    CHECK_EQ(callbacks->GetStatusAtServerSetup(), Session::Status::kConnecting);
    REQUIRE(WaitFor([&session]() { return session->GetStatus() == Session::Status::kReady; }));

    session->Disconnect();
    CHECK_EQ(session->GetStatus(), Session::Status::kNotConnected);
    CHECK(session->GetDefaultConnection() == nullptr);
    transport->Shutdown();
}

TEST_CASE("Integration - Subscribe")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, true);

    auto test_subscribe = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        // Make a subscription.
        FullTrackName ftn;
        ftn.name_space = TrackNamespace({ "namespace" });
        ftn.name = { 1, 2, 3 };
        const messages::Filter filter = messages::TrackFilter{ 1, 2, 3 };
        const auto handler = TestSubscribeHandler::Create(ftn, 0, std::nullopt, filter);
        const auto rendezvous_timeout = std::chrono::seconds{ 30 };
        handler->SetRendezvousTimeout(rendezvous_timeout);

        // When we subscribe, server should receive a subscribe.
        std::promise<TestServer::SubscribeDetails> promise;
        std::future<TestServer::SubscribeDetails> future = promise.get_future();
        server->SetSubscribePromise(std::move(promise));

        // Subscribe.
        CHECK_NOTHROW(session->SubscribeTrack(handler));

        // Server should receive the subscribe.
        auto status = future.wait_for(kDefaultTimeout);
        REQUIRE(status == std::future_status::ready);
        const auto& details = future.get();
        CHECK_EQ(details.track_full_name.name, ftn.name);
        CHECK_EQ(details.track_full_name.name_space, ftn.name_space);
        CHECK_EQ(details.subscribe_attributes.filter, filter);
        CHECK_EQ(details.subscribe_attributes.rendezvous_timeout, rendezvous_timeout);

        // Server should respond, track should go live.
        const bool track_live =
          WaitFor([&handler]() { return handler->GetStatus() == SubscribeTrackHandler::Status::kOk; });
        CHECK(track_live);
        CHECK_EQ(handler->GetStatus(), SubscribeTrackHandler::Status::kOk);

        // Pause/resume should cause request updates and oks to roundtrip.
        REQUIRE(handler->Pause());
        REQUIRE(handler->Resume());
        REQUIRE(WaitFor([&handler]() { return handler->RequestUpdateOks() == 2; }));

        // Test is complete, unsubscribe while we are connected.
        CHECK_NOTHROW(session->UnsubscribeTrack(handler));

        // Check track handler cleanup / strong reference cycles.
        CHECK_EQ(handler.use_count(), 1);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_subscribe("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_subscribe("https");
    }
    SUBCASE("QMUX")
    {
        test_subscribe("qmux");
    }
}

TEST_CASE("Integration - Publisher subscriber and transport priorities remain distinct")
{
    constexpr std::uint8_t publisher_priority = 23;
    constexpr std::uint8_t subscriber_priority = 71;
    constexpr std::uint8_t transport_priority = 11;

    auto test_priorities = [&](const std::string& protocol_scheme, TrackMode track_mode) {
        auto session_mgr = MakeTestSessionManager();
        auto server = MakeTestServer(session_mgr);
        auto [subscriber, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "priorities", "distinct" }), { 1 } };
        auto subscribe_handler = TestSubscribeHandler::Create(ftn, subscriber_priority, std::nullopt);

        std::promise<TestServer::SubscribeDetails> subscribe_promise;
        auto subscribe_future = subscribe_promise.get_future();
        server->SetSubscribePromise(std::move(subscribe_promise));
        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK_EQ(subscribe_future.get().subscribe_attributes.priority, subscriber_priority);
        REQUIRE(WaitFor([&]() { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        auto publish_handler = server->GetSubscriberPublishHandler(TrackHash(ftn).track_fullname_hash);
        REQUIRE(publish_handler != nullptr);
        publish_handler->SetDefaultTrackMode(track_mode);
        publish_handler->SetPublisherPriority(publisher_priority);
        publish_handler->SetPublishObjectPriority(transport_priority);
        const Bytes payload{ 0xAA, 0xBB, 0xCC };
        const ObjectHeaders headers{ .group_id = 1, .object_id = 0, .payload_length = payload.size() };
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);

        // Observe the transport's enqueue state, rather than just the handler's configured priority.
        if (track_mode == TrackMode::kStream) {
            auto stream = std::dynamic_pointer_cast<PicoQuicStream>(publish_handler->GetSubgroupStream(1, 0));
            REQUIRE(stream != nullptr);
            std::lock_guard lock(stream->tx_mutex);
            CHECK_EQ(stream->priority, transport_priority);
        } else {
            auto session = publish_handler->GetSession().lock();
            REQUIRE(session != nullptr);
            auto connection = std::dynamic_pointer_cast<PicoQuicConnection>(session->GetDefaultConnection());
            REQUIRE(connection != nullptr);
            // Only this thread publishes datagrams on this connection.
            CHECK_EQ(connection->dgram_priority, std::optional<std::uint8_t>{ transport_priority });
        }

        REQUIRE(WaitFor([&]() { return subscribe_handler->GetReceivedCount() == 1; }));
        const auto objects = subscribe_handler->GetReceivedObjects();
        REQUIRE_EQ(objects.size(), 1);
        CHECK_EQ(objects.front().priority, std::optional<std::uint8_t>{ publisher_priority });
        CHECK_EQ(objects.front().track_mode, std::optional<TrackMode>{ track_mode });
        CHECK_EQ(objects.front().data, payload);
        subscriber->UnsubscribeTrack(subscribe_handler);
    };

    SUBCASE("Raw QUIC subgroup")
    {
        test_priorities("moq", TrackMode::kStream);
    }
    SUBCASE("Raw QUIC datagram")
    {
        test_priorities("moq", TrackMode::kDatagram);
    }
    SUBCASE("WebTransport subgroup")
    {
        test_priorities("https", TrackMode::kStream);
    }
    SUBCASE("WebTransport datagram")
    {
        test_priorities("https", TrackMode::kDatagram);
    }
}

TEST_CASE("Integration - A datagram has its own priority alongside an open subgroup")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);
    auto [subscriber, callbacks] = MakeTestClient(session_mgr);
    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "priorities", "mixed" }), { 1 } };
    auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
    subscriber->SubscribeTrack(subscribe_handler);
    REQUIRE(WaitFor([&] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    auto publish_handler = server->GetSubscriberPublishHandler(TrackHash(ftn).track_fullname_hash);
    REQUIRE(publish_handler != nullptr);
    const Bytes payload{ 0xAA, 0xBB, 0xCC };
    const ObjectHeaders first{ .group_id = 1, .object_id = 0, .payload_length = payload.size(), .priority = 7 };
    auto datagram = first;
    datagram.object_id = 1;
    datagram.priority = 9;
    datagram.track_mode = TrackMode::kDatagram;
    auto last = first;
    last.object_id = 2;
    last.track_mode = TrackMode::kStream;

    REQUIRE_EQ(publish_handler->PublishObject(first, payload), PublishTrackHandler::PublishObjectStatus::kOk);
    REQUIRE_EQ(publish_handler->PublishObject(datagram, payload), PublishTrackHandler::PublishObjectStatus::kOk);
    REQUIRE_EQ(publish_handler->PublishObject(last, payload), PublishTrackHandler::PublishObjectStatus::kOk);

    REQUIRE(WaitFor([&] { return subscribe_handler->GetReceivedCount() == 3; }));
    const auto objects = subscribe_handler->GetReceivedObjects();
    for (const auto& expected : { first, datagram, last }) {
        const auto it =
          std::ranges::find(objects, expected.object_id, &TestSubscribeHandler::ReceivedObject::object_id);
        REQUIRE(it != objects.end());
        CHECK_EQ(it->group_id, expected.group_id);
        CHECK_EQ(it->priority, expected.priority);
        CHECK_EQ(it->track_mode, expected.track_mode.value_or(TrackMode::kStream));
        CHECK_EQ(it->data, payload);
    }
}

TEST_CASE("Integration - An inherited priority is resolved where it was advertised")
{
    // The test server advertises a default publisher priority of 1 in its SUBSCRIBE_OK, and
    // gives its own handlers the subscriber's priority, so neither can be mistaken for 37.
    constexpr std::uint8_t publish_default = 37;
    constexpr std::uint8_t subscribe_ok_default = 1;
    const messages::StreamHeaderProperties inherit{ true, messages::SubgroupIdType::kExplicit, false, true, true };
    const Bytes payload{ 0xAA, 0xBB, 0xCC };
    const ObjectHeaders headers{ .group_id = 1, .object_id = 0, .payload_length = payload.size() };
    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "priorities", "inherited" }), { 1 } };

    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);

    SUBCASE("Advertised in SUBSCRIBE_OK")
    {
        auto [subscriber, _] = MakeTestClient(session_mgr);
        auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(WaitFor([&] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        auto publish_handler = server->GetSubscriberPublishHandler(TrackHash(ftn).track_fullname_hash);
        REQUIRE(publish_handler != nullptr);
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload, inherit),
                   PublishTrackHandler::PublishObjectStatus::kOk);

        REQUIRE(WaitFor([&] { return subscribe_handler->GetReceivedCount() == 1; }));
        const auto object = subscribe_handler->GetReceivedObjects().front();
        CHECK_EQ(object.priority, std::optional<std::uint8_t>{ subscribe_ok_default });
        REQUIRE(object.stream_mode.has_value());
        CHECK_FALSE(object.stream_mode->default_priority);
    }

    SUBCASE("Advertised in PUBLISH and relayed by a server advertising another")
    {
        auto [publisher, _] = MakeTestClient(session_mgr);
        auto [subscriber, __] = MakeTestClient(session_mgr);
        auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, publish_default, 3, 5000, { 0, 0 });
        publisher->PublishTrack(publish_handler);
        REQUIRE(WaitFor([&] { return publish_handler->CanPublish(); }));

        auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(WaitFor([&] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        REQUIRE_EQ(publish_handler->PublishObject(headers, payload, inherit),
                   PublishTrackHandler::PublishObjectStatus::kOk);

        REQUIRE(WaitFor([&] { return subscribe_handler->GetReceivedCount() == 1; }));
        const auto object = subscribe_handler->GetReceivedObjects().front();
        CHECK_EQ(object.priority, std::optional<std::uint8_t>{ publish_default });
    }

    SUBCASE("Handed to a forwarding subscriber")
    {
        auto [subscriber, _] = MakeTestClient(session_mgr);
        auto subscribe_handler = TestForwardingSubscribeHandler::Create(ftn, 3);
        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(WaitFor([&] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        auto publish_handler = server->GetSubscriberPublishHandler(TrackHash(ftn).track_fullname_hash);
        REQUIRE(publish_handler != nullptr);
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload, inherit),
                   PublishTrackHandler::PublishObjectStatus::kOk);

        REQUIRE(WaitFor([&] { return subscribe_handler->GetSubgroupCount() == 1; }));
        const auto subgroup = subscribe_handler->GetSubgroups().front();
        CHECK_EQ(subgroup.priority, std::optional<std::uint8_t>{ subscribe_ok_default });
        CHECK_FALSE(subgroup.properties.default_priority);
    }
}

TEST_CASE("Integration - GOAWAY migration")
{
    const auto test_migration = [](const std::string& protocol_scheme) {
        auto session_mgr = MakeTestSessionManager();
        const auto old_relay_port = GetTestPort();
        const auto new_relay_port = static_cast<std::uint16_t>(old_relay_port + 1);

        auto old_relay =
          MakeTestServer(session_mgr, false, std::nullopt, std::nullopt, std::nullopt, std::nullopt, old_relay_port);
        auto new_relay =
          MakeTestServer(session_mgr, false, std::nullopt, std::nullopt, std::nullopt, std::nullopt, new_relay_port);

        // Connect the client to relay A and retain relay A's server-side session
        // so the test can originate GOAWAY from the peer.
        std::promise<std::shared_ptr<Session>> old_server_session_promise;
        auto old_server_session_future = old_server_session_promise.get_future();
        old_relay->SetSessionEstablishedPromise(std::move(old_server_session_promise));

        const auto client = MakeTestClient(
          session_mgr, true, std::nullopt, protocol_scheme, std::nullopt, TestClient::Create(), old_relay_port, 2);

        const auto& original_session = client.first;
        REQUIRE(old_server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto old_server_session = old_server_session_future.get();
        REQUIRE(old_server_session != nullptr);

        // Establish the original subscription on relay A.
        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "goaway", "migration" }), { 1, 2, 3 } };
        const messages::Filter filter = messages::TrackFilter{ 4, 5, 6 };
        const auto original_handler = TestSubscribeHandler::Create(ftn, 7, std::nullopt, filter);

        std::promise<TestServer::SubscribeDetails> old_subscribe_promise;
        auto old_subscribe_future = old_subscribe_promise.get_future();
        old_relay->SetSubscribePromise(std::move(old_subscribe_promise));
        original_session->SubscribeTrack(original_handler);

        REQUIRE(old_subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto old_subscribe = old_subscribe_future.get();
        REQUIRE(
          WaitFor([&original_handler] { return original_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));
        const auto old_connection = original_handler->GetConnection();
        REQUIRE(old_connection != nullptr);
        const auto original_request_id = original_handler->GetRequestId();
        REQUIRE(original_request_id.has_value());

        const FullTrackName publish_name{ TrackNamespace(std::vector<std::string>{ "goaway", "published" }),
                                          { 4, 5, 6 } };
        const auto publish_handler =
          PublishTrackHandler::Create(publish_name, TrackMode::kStream, 3, 3, 5000, { 0, 0 });
        const std::vector<messages::AuthToken> publish_auth_tokens{
            { messages::AuthTokenType::kApplicationDefined, { 0xAB, 0x00 } },
            { messages::AuthTokenType::kApplicationDefined, { 0xCD } },
        };
        publish_handler->SetAuthTokens(publish_auth_tokens);
        original_session->PublishTrack(publish_handler);
        REQUIRE(WaitFor([&publish_handler] { return publish_handler->CanPublish(); }));
        REQUIRE_EQ(publish_handler->GetConnection(), old_connection);

        // Observe the subscription being renegotiated on relay B, then redirect.
        std::promise<TestServer::SubscribeDetails> new_subscribe_promise;
        auto new_subscribe_future = new_subscribe_promise.get_future();
        new_relay->SetSubscribePromise(std::move(new_subscribe_promise));
        std::promise<std::vector<messages::AuthToken>> migrated_auth_promise;
        auto migrated_auth_future = migrated_auth_promise.get_future();
        new_relay->SetPublishAuthTokensPromise(std::move(migrated_auth_promise));

        old_server_session->GoAway(quicr::format("{}://{}:{}/relay", protocol_scheme, kIp, new_relay_port),
                                   std::chrono::seconds{ 5 });

        // Relay B must receive the same subscription intent and request identity.
        REQUIRE(new_subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto new_subscribe = new_subscribe_future.get();

        CHECK_EQ(new_subscribe.request_id, old_subscribe.request_id);
        CHECK_EQ(new_subscribe.track_full_name.name_space, old_subscribe.track_full_name.name_space);
        CHECK_EQ(new_subscribe.track_full_name.name, old_subscribe.track_full_name.name);
        CHECK_EQ(new_subscribe.subscribe_attributes.filter, old_subscribe.subscribe_attributes.filter);
        REQUIRE(migrated_auth_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK_EQ(migrated_auth_future.get(), publish_auth_tokens);

        // The original handler must be rebound in place to the original session's
        // new current connection.
        REQUIRE(WaitFor([&original_handler, &old_connection] {
            const auto connection = original_handler->GetConnection();
            return connection != nullptr && connection != old_connection &&
                   original_handler->GetStatus() == SubscribeTrackHandler::Status::kOk;
        }));

        const auto new_connection = original_handler->GetConnection();
        REQUIRE(new_connection != nullptr);
        CHECK_NE(new_connection, old_connection);
        CHECK_EQ(original_handler->GetRequestId(), original_request_id);
        REQUIRE(WaitFor([&original_session, &publish_handler, &new_connection] {
            return publish_handler->GetConnection() == new_connection && publish_handler->CanPublish() &&
                   original_session->GetDefaultConnection() == new_connection;
        }));
        CHECK_EQ(original_session->GetDefaultConnection(), new_connection);

        const Bytes payload{ 1, 2, 3 };
        CHECK_EQ(
          publish_handler->PublishObject(
            { .group_id = 0, .object_id = 0, .payload_length = payload.size(), .track_mode = TrackMode::kStream },
            payload),
          PublishTrackHandler::PublishObjectStatus::kOk);

        // Relay A is released only after the handler has cut over.
        CHECK(WaitFor([&old_connection] { return old_connection->GetStatus() != Connection::Status::kReady; }));
        CHECK_EQ(original_handler->GetConnection(), new_connection);
        CHECK_EQ(original_handler->GetRequestId(), original_request_id);
        CHECK_EQ(original_handler->GetStatus(), SubscribeTrackHandler::Status::kOk);
    };

    SUBCASE("Raw QUIC")
    {
        test_migration("moq");
    }
    SUBCASE("WebTransport")
    {
        test_migration("https");
    }
}

// TODO: Investigate pq qmux migration suport.
TEST_CASE("Integration - QMUX GOAWAY keeps the session on its connection")
{
    auto session_mgr = MakeTestSessionManager();
    const auto old_relay_port = GetTestPort();
    const auto new_relay_port = static_cast<std::uint16_t>(old_relay_port + 1);
    auto old_relay =
      MakeTestServer(session_mgr, true, std::nullopt, std::nullopt, std::nullopt, std::nullopt, old_relay_port);
    auto new_relay =
      MakeTestServer(session_mgr, true, std::nullopt, std::nullopt, std::nullopt, std::nullopt, new_relay_port);

    std::promise<std::shared_ptr<Session>> old_server_session_promise;
    auto old_server_session_future = old_server_session_promise.get_future();
    old_relay->SetSessionEstablishedPromise(std::move(old_server_session_promise));

    const auto [session, callbacks] =
      MakeTestClient(session_mgr, true, std::nullopt, "qmux", std::nullopt, TestClient::Create(), old_relay_port, 2);
    REQUIRE(old_server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto old_server_session = old_server_session_future.get();

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "goaway", "qmux" }), { 1 } };
    const auto handler = TestSubscribeHandler::Create(ftn, 7, std::nullopt);
    session->SubscribeTrack(handler);
    REQUIRE(WaitFor([&handler] { return handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    const auto connection = handler->GetConnection();

    std::promise<TestServer::SubscribeDetails> new_subscribe_promise;
    auto new_subscribe_future = new_subscribe_promise.get_future();
    new_relay->SetSubscribePromise(std::move(new_subscribe_promise));

    SUBCASE("QMUX redirect")
    {
        old_server_session->GoAway(quicr::format("moqt://{}:{}/relay", kIp, new_relay_port), std::chrono::seconds{ 5 });
    }
    SUBCASE("Incompatible WebTransport redirect")
    {
        old_server_session->GoAway(quicr::format("https://{}:{}/relay", kIp, new_relay_port),
                                   std::chrono::seconds{ 5 });
    }

    // For now, don't migrate.
    CHECK(new_subscribe_future.wait_for(kNegativeTimeout) == std::future_status::timeout);
    CHECK_EQ(handler->GetConnection(), connection);
    CHECK_EQ(handler->GetStatus(), SubscribeTrackHandler::Status::kOk);
    CHECK_EQ(session->GetDefaultConnection(), connection);
    CHECK_EQ(connection->GetStatus(), Connection::Status::kReady);
}

TEST_CASE("Integration - request GOAWAY migrates part of a session")
{
    const auto test_partial_migration = [](const std::string& protocol_scheme) {
        auto session_mgr = MakeTestSessionManager();
        const auto old_relay_port = GetTestPort();
        const auto new_relay_port = static_cast<std::uint16_t>(old_relay_port + 1);
        auto old_relay =
          MakeTestServer(session_mgr, false, std::nullopt, std::nullopt, std::nullopt, std::nullopt, old_relay_port);
        auto new_relay =
          MakeTestServer(session_mgr, false, std::nullopt, std::nullopt, std::nullopt, std::nullopt, new_relay_port);

        std::promise<std::shared_ptr<Session>> old_server_session_promise;
        auto old_server_session_future = old_server_session_promise.get_future();
        old_relay->SetSessionEstablishedPromise(std::move(old_server_session_promise));

        const auto client = MakeTestClient(
          session_mgr, true, std::nullopt, protocol_scheme, std::nullopt, TestClient::Create(), old_relay_port, 2);
        const auto& session = client.first;
        const auto old_connection = session->GetDefaultConnection();
        REQUIRE(old_connection != nullptr);
        REQUIRE(old_server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto old_server_session = old_server_session_future.get();
        REQUIRE(old_server_session != nullptr);

        const TrackNamespace track_namespace(std::vector<std::string>{ "partial", "migration" });
        const FullTrackName migrating_name{ track_namespace, { 1 } };
        const FullTrackName staying_name{ track_namespace, { 2 } };
        const auto migrating_handler = TestSubscribeHandler::Create(migrating_name, 0, std::nullopt);
        const auto staying_handler = TestSubscribeHandler::Create(staying_name, 0, std::nullopt);

        session->SubscribeTrack(migrating_handler);
        session->SubscribeTrack(staying_handler);
        REQUIRE(WaitFor([&migrating_handler, &staying_handler] {
            return migrating_handler->GetStatus() == SubscribeTrackHandler::Status::kOk &&
                   staying_handler->GetStatus() == SubscribeTrackHandler::Status::kOk;
        }));
        REQUIRE_EQ(migrating_handler->GetConnection(), old_connection);
        REQUIRE_EQ(staying_handler->GetConnection(), old_connection);
        const auto migrating_request_id = migrating_handler->GetRequestId();
        REQUIRE(migrating_request_id.has_value());

        const auto server_handler =
          old_relay->GetSubscriberPublishHandler(TrackHash(migrating_name).track_fullname_hash);
        REQUIRE(server_handler != nullptr);

        std::promise<TestServer::SubscribeDetails> new_subscribe_promise;
        auto new_subscribe_future = new_subscribe_promise.get_future();
        new_relay->SetSubscribePromise(std::move(new_subscribe_promise));

        const auto redirect_uri = quicr::format("{}://{}:{}/relay", protocol_scheme, kIp, new_relay_port);
        old_server_session->GoAway(redirect_uri, std::chrono::seconds{ 5 }, server_handler);
        REQUIRE(new_subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK_EQ(new_subscribe_future.get().request_id, *migrating_request_id);
        REQUIRE(WaitFor([&migrating_handler, &old_connection] {
            const auto connection = migrating_handler->GetConnection();
            return connection != nullptr && connection != old_connection &&
                   migrating_handler->GetStatus() == SubscribeTrackHandler::Status::kOk;
        }));

        CHECK_EQ(staying_handler->GetConnection(), old_connection);
        CHECK_EQ(migrating_handler->GetRequestId(), migrating_request_id);
        CHECK_EQ(staying_handler->GetStatus(), SubscribeTrackHandler::Status::kOk);
        CHECK_EQ(old_connection->GetStatus(), Connection::Status::kReady);
        CHECK_EQ(session->GetDefaultConnection(), old_connection);
    };

    SUBCASE("Raw QUIC")
    {
        test_partial_migration("moq");
    }
    SUBCASE("WebTransport")
    {
        test_partial_migration("https");
    }
}

TEST_CASE("Integration - Subscribe rejection preserves rendezvous error codes")
{
    auto test_error = [](const std::string& protocol_scheme) {
        const std::vector<std::pair<RequestErrorCode, ErrorCode>> errors{
            { RequestErrorCode::kDoesNotExist, ErrorCode::kDoesNotExist },
            { RequestErrorCode::kTimeout, ErrorCode::kTimeout }
        };
        for (const auto& error : errors) {
            const auto callback_error = error.first;
            const auto wire_error = error.second;
            CAPTURE(callback_error);
            auto session_mgr = MakeTestSessionManager();
            auto server = MakeTestServer(session_mgr);
            server->SetSubscribeError(callback_error, "Publisher unavailable");
            auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
            const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "rendezvous", "missing" }), { 1 } };
            auto handler = TestSubscribeHandler::Create(ftn, 0, std::nullopt);
            session->SubscribeTrack(handler);
            REQUIRE(WaitFor([&handler] { return handler->RequestErrorReceived(); }));
            CHECK(handler->GetRequestError() == wire_error);
        }
    };

    SUBCASE("Raw QUIC")
    {
        test_error("moq");
    }
    SUBCASE("WebTransport")
    {
        test_error("https");
    }
}

TEST_CASE("Integration - REQUEST_ERROR redirect migration")
{
    auto session_mgr = MakeTestSessionManager();
    const auto old_relay_port = GetTestPort();
    const auto new_relay_port = static_cast<std::uint16_t>(old_relay_port + 1);
    auto old_relay =
      MakeTestServer(session_mgr, false, std::nullopt, std::nullopt, std::nullopt, std::nullopt, old_relay_port);
    auto new_relay =
      MakeTestServer(session_mgr, false, std::nullopt, std::nullopt, std::nullopt, std::nullopt, new_relay_port);

    const FullTrackName redirected_name{ TrackNamespace(std::vector<std::string>{ "request-error", "replacement" }),
                                         { 2 } };
    old_relay->SetSubscribeError(RequestErrorCode::kRedirect,
                                 "Use the replacement relay",
                                 Redirect{
                                   .uri = "moq://" + kIp + ":" + std::to_string(new_relay_port) + "/relay",
                                   .track_namespace = redirected_name.name_space,
                                   .track_name = redirected_name.name,
                                   .request_id = std::nullopt,
                                 });

    std::promise<TestServer::SubscribeDetails> old_subscribe_promise;
    auto old_subscribe_future = old_subscribe_promise.get_future();
    old_relay->SetSubscribePromise(std::move(old_subscribe_promise));
    std::promise<TestServer::SubscribeDetails> new_subscribe_promise;
    auto new_subscribe_future = new_subscribe_promise.get_future();
    new_relay->SetSubscribePromise(std::move(new_subscribe_promise));

    auto [session, callbacks] =
      MakeTestClient(session_mgr, true, std::nullopt, "moq", std::nullopt, TestClient::Create(), old_relay_port, 2);
    const auto old_connection = session->GetDefaultConnection();
    REQUIRE(old_connection != nullptr);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "request-error", "redirect" }), { 1 } };
    const auto handler = TestSubscribeHandler::Create(ftn, 0, std::nullopt);
    session->SubscribeTrack(handler);

    REQUIRE(old_subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto old_subscribe = old_subscribe_future.get();
    REQUIRE(new_subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto new_subscribe = new_subscribe_future.get();
    CHECK_EQ(new_subscribe.request_id, old_subscribe.request_id);
    CHECK_EQ(new_subscribe.track_full_name.name_space, redirected_name.name_space);
    CHECK_EQ(new_subscribe.track_full_name.name, redirected_name.name);
    CHECK_EQ(handler->GetFullTrackName().name_space, ftn.name_space);
    CHECK_EQ(handler->GetFullTrackName().name, ftn.name);
    REQUIRE(WaitFor([&handler, &old_connection] {
        const auto connection = handler->GetConnection();
        return connection != nullptr && connection != old_connection &&
               handler->GetStatus() == SubscribeTrackHandler::Status::kOk;
    }));
    CHECK_EQ(session->GetDefaultConnection(), old_connection);
}

TEST_CASE("Integration - Datagram object roundtrip")
{
    auto test_datagrams = [](const std::string& protocol_scheme, const std::string& subscriber_scheme = "") {
        auto session_mgr = MakeTestSessionManager();
        auto server = MakeTestServer(session_mgr, true, std::nullopt, 2);
        auto [publisher, publisher_callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [subscriber, subscriber_callbacks] = MakeTestClient(
          session_mgr, true, std::nullopt, subscriber_scheme.empty() ? protocol_scheme : subscriber_scheme);

        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "datagram", "roundtrip" }), { 1 } };
        auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kDatagram, 3, 3, 5000, { 0, 0 });
        publisher->PublishTrack(publish_handler);
        REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

        auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(WaitFor(
          [&subscribe_handler]() { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        constexpr std::uint64_t object_count = 5;
        const Extensions extensions{ { 1, { { 0xAA, 0xBB } } } };
        for (std::uint64_t i = 0; i < object_count; ++i) {
            const Bytes payload = Bytes{ static_cast<std::uint8_t>(i), 0x5A, 0xA5 };
            const ObjectHeaders headers{ .group_id = 10 + i,
                                         .object_id = 20 + i,
                                         .payload_length = payload.size(),
                                         .status = ObjectStatus::kAvailable,
                                         .priority = static_cast<std::uint8_t>(7 + i),
                                         .ttl = 5000,
                                         .track_mode = TrackMode::kDatagram,
                                         .extensions = extensions };
            REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        }

        REQUIRE(WaitFor([&subscribe_handler]() { return subscribe_handler->GetReceivedCount() == object_count; }));
        const auto objects = subscribe_handler->GetReceivedObjects();
        REQUIRE_EQ(objects.size(), object_count);
        for (std::size_t i = 0; i < objects.size(); ++i) {
            // Datagram arrival order is not guaranteed.
            const auto it = std::find_if(
              objects.begin(), objects.end(), [i](const auto& object) { return object.object_id == 20 + i; });
            REQUIRE(it != objects.end());
            const auto& object = *it;
            CHECK_EQ(object.group_id, 10 + i);
            CHECK_EQ(object.object_id, 20 + i);
            CHECK_EQ(object.status, ObjectStatus::kAvailable);
            CHECK_EQ(object.priority, std::optional<std::uint8_t>{ static_cast<std::uint8_t>(7 + i) });
            CHECK_EQ(object.track_mode, TrackMode::kDatagram);
            CHECK_EQ(object.extensions, extensions);
            CHECK_EQ(object.data, (Bytes{ static_cast<std::uint8_t>(i), 0x5A, 0xA5 }));
        }
    };

    SUBCASE("Raw QUIC")
    {
        test_datagrams("moq");
    }
    SUBCASE("WebTransport")
    {
        test_datagrams("https");
    }
    SUBCASE("QMUX datagrams")
    {
        test_datagrams("qmux");
    }
    SUBCASE("QUIC publisher QMUX subscriber")
    {
        test_datagrams("moq", "qmux");
    }
}

TEST_CASE("Integration - Subscribe metrics report received payload")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);

    auto test_metrics = [&](const std::string& protocol_scheme) {
        auto [subscriber, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme, kMetricsTestIntervalMs);
        auto [publisher, __] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "metrics", "subscribe" }), { 1 } };

        auto publish_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 3, 5000, [](const auto&) {});
        publisher->PublishTrack(publish_handler);
        REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

        auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);

        constexpr std::uint64_t to_publish = 5;
        std::promise<void> received_promise;
        auto received_future = received_promise.get_future();
        subscribe_handler->SetObjectCountPromise(to_publish, std::move(received_promise));

        std::promise<SubscribeTrackMetrics> initial_metrics_promise;
        auto initial_metrics_future = initial_metrics_promise.get_future();
        subscribe_handler->SetMetricsPromise(std::move(initial_metrics_promise));

        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(WaitFor(
          [&subscribe_handler]() { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        // Discard the first sample so publishing starts at the beginning of a sampling interval.
        REQUIRE_EQ(initial_metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);
        initial_metrics_future.get();

        std::promise<SubscribeTrackMetrics> metrics_promise;
        auto metrics_future = metrics_promise.get_future();
        subscribe_handler->SetMetricsPromise(std::move(metrics_promise));

        const std::vector<std::uint8_t> payload(1024, 0x5a);
        for (std::uint64_t i = 0; i < to_publish; i++) {
            const ObjectHeaders headers{ .group_id = 0,
                                         .object_id = i,
                                         .subgroup_id = 0,
                                         .payload_length = payload.size(),
                                         .status = ObjectStatus::kAvailable,
                                         .priority = 3,
                                         .ttl = 5000,
                                         .track_mode = TrackMode::kStream };
            REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        }
        REQUIRE_EQ(received_future.wait_for(kDefaultTimeout), std::future_status::ready);
        REQUIRE_EQ(metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);

        // Check metrics emitted as expected.
        const auto metrics = metrics_future.get();
        CHECK_GT(metrics.last_sample_time, 0);
        CHECK_EQ(metrics.objects_received, to_publish);
        CHECK_EQ(metrics.bytes_received, payload.size() * to_publish);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_metrics("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_metrics("https");
    }
}

TEST_CASE("Integration - Connection metrics reach the server callbacks")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2, std::nullopt, kMetricsTestIntervalMs);

    std::promise<TestServer::ConnectionMetricsDetails> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    server->SetConnectionMetricsPromise(std::move(metrics_promise));

    auto [first, _] = MakeTestClient(session_mgr);

    REQUIRE_EQ(metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);
    const auto sample = metrics_future.get();

    // Server mode delivers to the callbacks object, so a relay reads connection metrics without
    // deriving from Session.
    CHECK_NE(sample.session, nullptr);
    CHECK_GT(sample.metrics.last_sample_time, 0);

    // An established connection has round trip samples, so the sample carries real values.
    CHECK_GT(sample.metrics.quic.srtt_us.value_count, 0);

    // One callbacks instance serves every session on the listening transport, and each sample names
    // its own session, which is how a relay tells connections apart.
    auto [second, __] = MakeTestClient(session_mgr);
    REQUIRE(WaitFor([&server]() { return server->GetMetricsReportingSessionCount() >= 2; }));
}

TEST_CASE("Integration - Publish metrics report transmitted objects")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto test_metrics = [&](const std::string& protocol_scheme) {
        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme, kMetricsTestIntervalMs);

        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "metrics", "publish" }), { 1 } };
        auto publish_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 3, 5000, [](const auto&) {});

        std::promise<PublishTrackMetrics> initial_metrics_promise;
        auto initial_metrics_future = initial_metrics_promise.get_future();
        publish_handler->SetMetricsPromise(std::move(initial_metrics_promise));

        publisher->PublishTrack(publish_handler);
        REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

        // Discard the first sample so publishing starts at the beginning of a sampling interval.
        REQUIRE_EQ(initial_metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);
        initial_metrics_future.get();

        std::promise<PublishTrackMetrics> metrics_promise;
        auto metrics_future = metrics_promise.get_future();
        publish_handler->SetMetricsPromise(std::move(metrics_promise));

        constexpr std::uint64_t to_publish = 5;
        const std::vector<std::uint8_t> payload(1024, 0x5a);
        for (std::uint64_t i = 0; i < to_publish; i++) {
            const ObjectHeaders headers{ .group_id = 0,
                                         .object_id = i,
                                         .subgroup_id = 0,
                                         .payload_length = payload.size(),
                                         .status = ObjectStatus::kAvailable,
                                         .priority = 3,
                                         .ttl = 5000,
                                         .track_mode = TrackMode::kStream };
            REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        }
        REQUIRE_EQ(metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);

        // Check metrics are as expected.
        const auto metrics = metrics_future.get();
        CHECK_GT(metrics.last_sample_time, 0);
        CHECK_EQ(metrics.objects_published, to_publish);
        CHECK_EQ(metrics.bytes_published, payload.size() * to_publish);
        CheckSampledMetric(metrics.quic.tx_queue_size);
        CheckSampledMetric(metrics.quic.tx_object_duration_us);

        // These metrics will be zero (correctly).
        CHECK_EQ(metrics.objects_dropped_not_ok, 0);
        CHECK_EQ(metrics.quic.tx_buffer_drops, 0);
        CHECK_EQ(metrics.quic.tx_queue_discards, 0);
        CHECK_EQ(metrics.quic.tx_queue_expired, 0);
        CHECK_EQ(metrics.quic.tx_delayed_callback, 0);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_metrics("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_metrics("https");
    }
}

TEST_CASE("Integration - Publish metrics include a stream that closed during the period")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, "moq", kMetricsTestIntervalMs);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "metrics", "closed_stream" }), { 1 } };
    auto publish_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 3, 5000, [](const auto&) {});

    std::promise<PublishTrackMetrics> initial_metrics_promise;
    auto initial_metrics_future = initial_metrics_promise.get_future();
    publish_handler->SetMetricsPromise(std::move(initial_metrics_promise));

    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

    // Discard the first sample so publishing starts at the beginning of a sampling interval.
    REQUIRE_EQ(initial_metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);
    initial_metrics_future.get();

    std::promise<PublishTrackMetrics> metrics_promise;
    auto metrics_future = metrics_promise.get_future();
    publish_handler->SetMetricsPromise(std::move(metrics_promise));

    constexpr std::uint64_t to_publish = 5;
    const std::vector<std::uint8_t> payload(1024, 0x5a);
    for (std::uint64_t i = 0; i < to_publish; i++) {
        const ObjectHeaders headers{ .group_id = 0,
                                     .object_id = i,
                                     .subgroup_id = 0,
                                     .payload_length = payload.size(),
                                     .status = ObjectStatus::kAvailable,
                                     .priority = 3,
                                     .ttl = 5000,
                                     .track_mode = TrackMode::kStream };
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
    }

    // Ending the subgroup closes its stream, leaving the whole period's transmit activity on a
    // stream that is gone before the period is sampled.
    publish_handler->EndSubgroup(0, 0, true);

    REQUIRE_EQ(metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);

    // Queue size is only sampled by the periodic congestion check, which a stream this short-lived can miss.
    const auto metrics = metrics_future.get();
    CheckSampledMetric(metrics.quic.tx_object_duration_us);
    CHECK_EQ(metrics.quic.tx_object_duration_us.value_count, to_publish);
}

/// Publish `count` objects of `size` bytes on group 0, subgroup 0, returning how many were accepted.
static std::uint64_t
PublishBulk(PublishTrackHandler& handler, const std::uint64_t count, const std::size_t size, const std::uint32_t ttl)
{
    const std::vector<std::uint8_t> payload(size, 0x5a);
    std::uint64_t accepted = 0;
    for (std::uint64_t i = 0; i < count; i++) {
        const ObjectHeaders headers{ .group_id = 0,
                                     .object_id = i,
                                     .subgroup_id = 0,
                                     .payload_length = payload.size(),
                                     .status = ObjectStatus::kAvailable,
                                     .priority = 3,
                                     .ttl = ttl,
                                     .track_mode = TrackMode::kStream };
        if (handler.PublishObject(headers, payload) == PublishTrackHandler::PublishObjectStatus::kOk) {
            accepted++;
        }
    }
    return accepted;
}

/// @returns True once every accepted object has been reported as dequeued, expired or discarded.
static bool
WaitForAllAccounted(CallbackPublishTrackHandler& handler, const std::uint64_t accepted)
{
    return WaitFor(
      [&] {
          const auto metrics = handler.LatestMetrics();
          return metrics.has_value() &&
                 metrics->quic.tx_queue_expired + metrics->quic.tx_queue_discards + handler.ObjectsDequeued() >=
                   accepted;
      },
      kMetricsTestTimeout * 5);
}

TEST_CASE("Integration - Queued objects that expire are counted as expired")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    // Millisecond buckets, so a 1 ms TTL expires on time rather than at the default 500 ms granularity.
    auto client_config = MakeTestClientConfig("moq");
    client_config.transport_config.metrics_sample_ms = kMetricsTestIntervalMs;
    client_config.transport_config.time_queue_bucket_interval = 1;
    const auto publisher = session_mgr.AddTransport(client_config, TestClient::Create()).lock();
    REQUIRE(publisher != nullptr);
    REQUIRE(WaitFor([&] { return publisher->GetStatus() == Session::Status::kReady; }));

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "metrics", "expired" }), { 1 } };
    auto publish_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 3, 1, [](const auto&) {});
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

    const auto accepted = PublishBulk(*publish_handler, 200, 64 * 1024, 1);
    REQUIRE(WaitForAllAccounted(*publish_handler, accepted));

    const auto metrics = publish_handler->LatestMetrics().value();
    CHECK_GT(metrics.quic.tx_queue_expired, 0);
    CHECK_EQ(metrics.quic.tx_queue_expired + metrics.quic.tx_queue_discards + publish_handler->ObjectsDequeued(),
             accepted);
}

TEST_CASE("Integration - Objects still queued when a subgroup is reset are counted as discarded")
{
    auto session_mgr = MakeTestSessionManager();
    // Keep the sender flow-control blocked so the reset deterministically finds objects in its application queue.
    auto server = MakeTestServer(session_mgr, false, std::nullopt, std::nullopt, 1024);
    auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, "moq", kMetricsTestIntervalMs);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "metrics", "discarded" }), { 1 } };
    auto publish_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 3, 2000, [](const auto&) {});
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

    constexpr std::uint64_t to_publish = 200;
    REQUIRE_EQ(PublishBulk(*publish_handler, to_publish, 64 * 1024, 2000), to_publish);
    publish_handler->EndSubgroup(0, 0, false);
    REQUIRE(WaitForAllAccounted(*publish_handler, to_publish));

    const auto metrics = publish_handler->LatestMetrics().value();
    CHECK_EQ(metrics.quic.tx_queue_expired, 0);
    CHECK_GT(metrics.quic.tx_queue_discards, 0);
    CHECK_EQ(metrics.quic.tx_queue_discards + publish_handler->ObjectsDequeued(), to_publish);
}

TEST_CASE("Integration - A stream draining after its handler is gone keeps recording safely")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);
    auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, "moq", kMetricsTestIntervalMs);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "metrics", "orphaned" }), { 1 } };
    auto publish_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 3, 5000, [](const auto&) {});
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

    // Ending the subgroup cleanly leaves its stream sending what is queued after the handler is gone.
    REQUIRE_EQ(PublishBulk(*publish_handler, 200, 64 * 1024, 5000), 200);
    publish_handler->EndSubgroup(0, 0, true);
    publisher->UnpublishTrack(publish_handler);
    publish_handler.reset();

    std::this_thread::sleep_for(std::chrono::milliseconds(kMetricsTestIntervalMs * 3));
    CHECK_EQ(publisher->GetStatus(), Session::Status::kReady);
}

TEST_CASE("Integration - Track metrics do not recount a stream's bytes each sample")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);

    auto [subscriber, _] = MakeTestClient(session_mgr, true, std::nullopt, "moq", kMetricsTestIntervalMs);
    auto [publisher, __] = MakeTestClient(session_mgr, true, std::nullopt, "moq");

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "metrics", "no_recount" }), { 1 } };

    auto publish_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 3, 5000, [](const auto&) {});
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

    auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);

    constexpr std::uint64_t to_publish = 5;
    std::promise<void> received_promise;
    auto received_future = received_promise.get_future();
    subscribe_handler->SetObjectCountPromise(to_publish, std::move(received_promise));

    subscriber->SubscribeTrack(subscribe_handler);
    REQUIRE(
      WaitFor([&subscribe_handler]() { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    const std::vector<std::uint8_t> payload(1024, 0x5a);
    for (std::uint64_t i = 0; i < to_publish; i++) {
        const ObjectHeaders headers{ .group_id = 0,
                                     .object_id = i,
                                     .subgroup_id = 0,
                                     .payload_length = payload.size(),
                                     .status = ObjectStatus::kAvailable,
                                     .priority = 3,
                                     .ttl = 5000,
                                     .track_mode = TrackMode::kStream };
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
    }
    REQUIRE_EQ(received_future.wait_for(kDefaultTimeout), std::future_status::ready);

    // A stream reports lifetime totals, so a track that adds each sample whole would keep growing
    // across these idle samples without anything arriving.
    std::uint64_t previous_bytes = 0;
    for (int sample = 0; sample < 3; sample++) {
        std::promise<SubscribeTrackMetrics> metrics_promise;
        auto metrics_future = metrics_promise.get_future();
        subscribe_handler->SetMetricsPromise(std::move(metrics_promise));

        REQUIRE_EQ(metrics_future.wait_for(kMetricsTestTimeout), std::future_status::ready);
        const auto bytes_received = metrics_future.get().bytes_received;

        if (sample > 0) {
            CHECK_EQ(bytes_received, previous_bytes);
        }
        previous_bytes = bytes_received;
    }

    CHECK_GT(previous_bytes, 0);
}

TEST_CASE("Integration - Unsubscribe resets the subscribe request stream")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, true);

    auto test_unsubscribe = [&](const std::string& protocol_scheme) {
        const auto client = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto& session = client.first;
        const auto& callbacks = client.second;

        FullTrackName ftn;
        ftn.name_space = TrackNamespace({ "namespace" });
        ftn.name = { 1, 2, 3 };
        const auto handler = TestSubscribeHandler::Create(ftn, 0, std::nullopt);

        std::promise<TestServer::SubscribeDetails> sub_promise;
        std::future<TestServer::SubscribeDetails> sub_future = sub_promise.get_future();
        server->SetSubscribePromise(std::move(sub_promise));

        std::promise<void> unsub_promise;
        std::future<void> unsub_future = unsub_promise.get_future();
        server->SetUnsubscribePromise(std::move(unsub_promise));

        // Subscribe and wait for the track to go live.
        CHECK_NOTHROW(session->SubscribeTrack(handler));
        REQUIRE(sub_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        sub_future.get();
        REQUIRE(WaitFor([&handler]() { return handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));
        const auto request_stream_ids = GetOpenRequestStreamIds(session);
        REQUIRE(request_stream_ids.size() == 1);
        const auto request_stream_id = *request_stream_ids.begin();

        const auto connection = std::static_pointer_cast<PicoQuicConnection>(session->GetDefaultConnection());
        const auto request_stream = connection->GetStream(request_stream_id);
        REQUIRE(request_stream != nullptr);
        const auto publisher = server->GetSubscriberPublishHandler(TrackHash(ftn).track_fullname_hash);
        REQUIRE(publisher != nullptr);

        // Cancellation must close every open data stream as well as the request stream.
        std::vector<std::shared_ptr<Stream>> data_streams;
        const std::vector<std::uint8_t> payload(64, 0x5a);
        for (std::uint64_t group_id = 0; group_id < 2; ++group_id) {
            const ObjectHeaders headers{ .group_id = group_id,
                                         .object_id = 0,
                                         .subgroup_id = 0,
                                         .payload_length = payload.size(),
                                         .status = ObjectStatus::kAvailable,
                                         .priority = 3,
                                         .ttl = 10'000,
                                         .track_mode = TrackMode::kStream };
            REQUIRE_EQ(publisher->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
            REQUIRE(WaitFor([&] { return handler->GetReceivedCount() == group_id + 1; }));
            const auto data_stream = publisher->GetSubgroupStream(group_id, 0);
            REQUIRE(data_stream != nullptr);
            data_streams.push_back(data_stream);
        }

        // Pausing must not prevent cancellation and detachment of the request.
        handler->Pause();
        REQUIRE_EQ(handler->GetStatus(), SubscribeTrackHandler::Status::kPaused);
        CHECK_NOTHROW(session->UnsubscribeTrack(handler));
        CHECK_FALSE(handler->GetRequestId().has_value());
        CHECK_FALSE(handler->GetReceivedTrackAlias().has_value());
        CHECK_EQ(handler->GetStatus(), SubscribeTrackHandler::Status::kNotSubscribed);
        CHECK_NOTHROW(session->UnsubscribeTrack(handler));

        // The peer should see that we closed our SUBSCRIBE request stream with RESET.
        REQUIRE(WaitFor([&]() { return server->WasStreamReset(request_stream_id).has_value(); }));
        CHECK(server->WasStreamReset(request_stream_id) == true);

        // We should see that the peer RESET their side in response.
        REQUIRE(WaitFor([&] {
            const auto flags = callbacks->CheckStreamState(request_stream_id);
            return flags && flags->contains(StreamClosedFlag::kReset);
        }));

        CHECK(WaitFor([&] { return !request_stream->IsOpen(); }));
        for (const auto& data_stream : data_streams) {
            const auto data_stream_id = data_stream->GetStreamId();
            CAPTURE(data_stream_id);
            // Draft-18 §5.1.1 requires RESET for each open subgroup after STOP_SENDING.
            REQUIRE(WaitFor([&] {
                const auto flags = callbacks->CheckStreamState(data_stream_id);
                return flags && flags->contains(StreamClosedFlag::kReset);
            }));
            CHECK(WaitFor([&] { return !data_stream->IsOpen(); }));
            CHECK(WaitFor([&] { return connection->GetStream(data_stream_id) == nullptr; }));
        }

        // Callback should fire.
        REQUIRE(unsub_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK_NOTHROW(unsub_future.get());
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_unsubscribe("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_unsubscribe("https");
    }
    SUBCASE("QMUX")
    {
        test_unsubscribe("qmux");
    }
}

TEST_CASE("Integration - Unsubscribe cancels a publisher-initiated subscription")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, true);

    auto test_unsubscribe = [&](const std::string& protocol_scheme) {
        const auto client = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto& session = client.first;
        const auto& callbacks = client.second;

        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "unsubscribe", "publish" }), { 1 } };
        const auto publisher = TestPublishTrackHandler::Create(ftn, TrackMode::kStream, 1, 1, 5000, { 0, 0 });
        CHECK_NOTHROW(session->PublishTrack(publisher));
        REQUIRE(WaitFor([&] { return publisher->GetStatus() == PublishTrackHandler::Status::kOk; }));
        const auto request_stream_ids = GetOpenRequestStreamIds(session);
        REQUIRE(request_stream_ids.size() == 1);
        const auto request_stream_id = *request_stream_ids.begin();

        const auto subscriber = server->GetPublisherSubscribeHandler(TrackHash(ftn).track_fullname_hash);
        REQUIRE(subscriber != nullptr);
        const auto server_session = subscriber->GetSession().lock();
        REQUIRE(server_session != nullptr);

        // Draft-18 §5.1: the subscriber terminates a PUBLISH-initiated subscription with STOP_SENDING too.
        CHECK_NOTHROW(server_session->UnsubscribeTrack(subscriber));
        CHECK_FALSE(subscriber->GetRequestId().has_value());
        CHECK_FALSE(subscriber->GetReceivedTrackAlias().has_value());
        CHECK_EQ(subscriber->GetStatus(), SubscribeTrackHandler::Status::kNotSubscribed);

        REQUIRE(WaitFor([&] {
            const auto flags = callbacks->CheckStreamState(request_stream_id);
            return flags && flags->contains(StreamClosedFlag::kStopSending);
        }));
        CHECK(WaitFor([&] { return publisher->GetStatus() == PublishTrackHandler::Status::kUnsubscribed; }));
        CHECK(WaitFor([&] { return GetOpenRequestStreamIds(session).empty(); }));
    };

    SUBCASE("Raw QUIC")
    {
        test_unsubscribe("moq");
    }
    SUBCASE("WebTransport")
    {
        test_unsubscribe("https");
    }
    SUBCASE("QMUX")
    {
        test_unsubscribe("qmux");
    }
}

TEST_CASE("Integration - UnsubscribeReceived when client UnsubscribeTrack")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto test_unsubscribe_received = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        FullTrackName ftn;
        ftn.name_space = TrackNamespace({ "namespace" });
        ftn.name = { 1, 2, 3 };
        const auto handler = SubscribeTrackHandler::Create(ftn, 0, std::nullopt);

        std::promise<TestServer::SubscribeDetails> sub_promise;
        std::future<TestServer::SubscribeDetails> sub_future = sub_promise.get_future();
        server->SetSubscribePromise(std::move(sub_promise));

        std::promise<TestServer::UnsubscribeReceivedDetails> unsub_received_promise;
        std::future<TestServer::UnsubscribeReceivedDetails> unsub_received_future = unsub_received_promise.get_future();
        server->SetUnsubscribeReceivedPromise(std::move(unsub_received_promise));
        server->SetExpectedUnsubscribeHandlerType(TestServer::UnsubscribeReceivedDetails::HandlerType::kSubscribeTrack);

        CHECK_NOTHROW(session->SubscribeTrack(handler));
        REQUIRE(sub_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto request_id = sub_future.get().request_id;
        REQUIRE(WaitFor([&handler]() { return handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));
        const auto request_stream_ids = GetOpenRequestStreamIds(session);
        REQUIRE(request_stream_ids.size() == 1);
        const auto request_stream_id = *request_stream_ids.begin();

        CHECK_NOTHROW(session->UnsubscribeTrack(handler));

        REQUIRE(WaitFor([&]() { return server->WasStreamReset(request_stream_id).has_value(); }));
        CHECK(server->WasStreamReset(request_stream_id));

        REQUIRE(unsub_received_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto& details = unsub_received_future.get();
        CHECK_EQ(details.request_id, request_id);
        CHECK(details.handler_type == TestServer::UnsubscribeReceivedDetails::HandlerType::kSubscribeTrack);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_unsubscribe_received("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_unsubscribe_received("https");
    }
}

TEST_CASE("Integration - Rejected request closes both stream directions")
{
    auto test_rejection = [](const std::string& protocol_scheme) {
        auto session_mgr = MakeTestSessionManager();
        auto server = MakeTestServer(session_mgr);

        // Setup to blanket reject the request.
        server->SetSubscribeError(RequestErrorCode::kDoesNotExist, "Track does not exist");
        const auto client = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto& session = client.first;
        const auto& callbacks = client.second;

        // Subscribe and get our request's stream ID.
        const FullTrackName ftn{ TrackNamespace({ "missing" }), { 1 } };
        auto handler = TestSubscribeHandler::Create(ftn, 0, std::nullopt);
        CHECK_NOTHROW(session->SubscribeTrack(handler));

        // Ensure we get REQUEST_ERROR from the peer before any stream closure.
        REQUIRE(WaitFor([&handler] { return handler->RequestErrorReceived(); }));

        // The peer FINs their side, our remaining direction must close too, and the request must
        // leave the transport.
        const auto request_stream_id = RequireRequestStreamClosed(session, callbacks, server);
        CHECK(callbacks->CheckStreamState(request_stream_id)->contains(StreamClosedFlag::kFin));
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_rejection("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_rejection("https");
    }
}

TEST_CASE("Integration - Rejected publish ends the publish handler")
{
    auto test_rejection = [](const std::string& protocol_scheme) {
        auto session_mgr = MakeTestSessionManager();
        auto server = MakeTestServer(session_mgr);

        // Setup to blanket reject the request.
        server->SetPublishError(PublishErrorCode::kRejected, "Publish rejected");
        const auto client = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto& session = client.first;
        const auto& callbacks = client.second;

        const FullTrackName ftn{ TrackNamespace({ "rejected" }), { 1 } };
        const auto handler = TestPublishTrackHandler::Create(ftn, TrackMode::kStream, 1, 1, 5000, { 0, 0 });
        CHECK_NOTHROW(session->PublishTrack(handler));

        // The peer FINs their side after REQUEST_ERROR, and ours must close too.
        const auto request_stream_id = RequireRequestStreamClosed(session, callbacks, server);
        CHECK(callbacks->CheckStreamState(request_stream_id)->contains(StreamClosedFlag::kFin));

        // The rejected publish must not be left pending.
        CHECK(WaitFor([&] { return handler->GetStatus() == PublishTrackHandler::Status::kDoneByFin; }));
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_rejection("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_rejection("https");
    }
}

TEST_CASE("Integration - PUBLISH authorization tokens reach the receiving application")
{
    struct AuthPublishHandler : TestPublishTrackHandler
    {
        using TestPublishTrackHandler::TestPublishTrackHandler;
        std::promise<ErrorCode> rejected;

        void RequestError(ErrorCode code, std::string) override { rejected.set_value(code); }
    };

    const auto check_auth = [](const std::string& protocol, bool reject) {
        auto session_mgr = MakeTestSessionManager();
        auto server = MakeTestServer(session_mgr);
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol);
        std::promise<std::vector<messages::AuthToken>> credentials;
        auto received = credentials.get_future();
        server->SetPublishAuthTokensPromise(std::move(credentials));
        if (reject) {
            server->SetPublishError(PublishErrorCode::kNotAuthorized, "Publish not authorized");
        }

        const FullTrackName ftn{ TrackNamespace({ "auth" }), { 1 } };
        const auto handler = std::make_shared<AuthPublishHandler>(ftn, TrackMode::kStream, 1, 1, 5000);
        const std::vector<messages::AuthToken> tokens{ { messages::AuthTokenType::kApplicationDefined, { 0xAB, 0x00 } },
                                                       { messages::AuthTokenType::kApplicationDefined, { 0xCD } } };
        handler->SetAuthTokens(tokens);
        auto rejected = handler->rejected.get_future();
        session->PublishTrack(handler);

        REQUIRE(received.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK(received.get() == tokens);
        if (reject) {
            REQUIRE(rejected.wait_for(kDefaultTimeout) == std::future_status::ready);
            CHECK(rejected.get() == ErrorCode::kUnauthorized);
        } else {
            CHECK(WaitFor([&] { return handler->GetStatus() == PublishTrackHandler::Status::kOk; }));
        }
    };

    SUBCASE("Accept")
    {
        CAPTURE("Accept");
        SUBCASE("Raw QUIC")
        {
            CAPTURE("Raw QUIC");
            check_auth("moq", false);
        }
        SUBCASE("WebTransport")
        {
            CAPTURE("WebTransport");
            check_auth("https", false);
        }
    }

    SUBCASE("Reject")
    {
        CAPTURE("Reject");
        SUBCASE("Raw QUIC")
        {
            CAPTURE("Raw QUIC");
            check_auth("moq", true);
        }
        SUBCASE("WebTransport")
        {
            CAPTURE("WebTransport");
            check_auth("https", true);
        }
    }
}

TEST_CASE("Integration - Cancelling a subgroup")
{
    auto test_subgroup_cancel = [&](const std::string& protocol_scheme) {
        auto session_mgr = MakeTestSessionManager();
        auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);
        auto [subscriber_client, subscriber_callbacks] =
          MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [publisher_client, publisher_callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        FullTrackName ftn;
        ftn.name_space = TrackNamespace(std::vector<std::string>{ "test", "subgroup", "cancel" });
        ftn.name = { 0x01 };
        const auto track_alias = TrackHash(ftn).track_fullname_hash;

        // Lookup subscriber on relay.
        std::promise<TestServer::SubscribeDetails> subscribe_promise;
        auto subscribe_future = subscribe_promise.get_future();
        server->SetSubscribePromise(std::move(subscribe_promise));

        // Subscription should survive subgroup cancel.
        std::promise<TestServer::UnsubscribeReceivedDetails> unsubscribe_promise;
        auto unsubscribe_future = unsubscribe_promise.get_future();
        server->SetUnsubscribeReceivedPromise(std::move(unsubscribe_promise));

        // Sub.
        auto sub_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
        subscriber_client->SubscribeTrack(sub_handler);
        REQUIRE(WaitFor([&] { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));
        REQUIRE(subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        subscribe_future.get();

        // Pub.
        auto pub_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 1000, { 0, 0 });
        publisher_client->PublishTrack(pub_handler);
        REQUIRE(WaitFor([&] { return pub_handler->CanPublish(); }));

        const auto publish_object = [&pub_handler](std::uint64_t group_id) {
            std::vector<std::uint8_t> payload(64, static_cast<std::uint8_t>(group_id));
            const ObjectHeaders headers{ .group_id = group_id,
                                         .object_id = 0,
                                         .subgroup_id = 0,
                                         .payload_length = payload.size(),
                                         .status = ObjectStatus::kAvailable,
                                         .priority = 3,
                                         .ttl = 1000,
                                         .track_mode = TrackMode::kStream,
                                         .extensions = std::nullopt,
                                         .immutable_extensions = std::nullopt };
            CHECK_EQ(pub_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        };

        // Open subgroup stream.
        publish_object(0);
        REQUIRE(WaitFor([&] { return sub_handler->GetReceivedCount() >= 1; }));
        const auto server_pub_handler = server->GetSubscriberPublishHandler(track_alias);
        REQUIRE(server_pub_handler != nullptr);
        const auto subgroup_stream = server_pub_handler->GetSubgroupStream(0, 0);
        REQUIRE(subgroup_stream != nullptr);

        // If the subscriber cancels the subgroup, everything else should work.
        // TODO: Replace with subgroup cancel API if it exists.
        server->MockStreamClosed(track_alias, subgroup_stream, StreamClosedFlag::kStopSending);
        CHECK(server_pub_handler->GetCancelledSubgroups() ==
              std::vector<std::pair<std::uint64_t, std::uint64_t>>{ { 0, 0 } });

        // Everything else should continue as normal: request + publishing.
        CHECK(server_pub_handler->CanPublish());
        CHECK(unsubscribe_future.wait_for(kNegativeTimeout) == std::future_status::timeout);
        publish_object(1);
        CHECK(WaitFor([&] { return sub_handler->GetReceivedCount() >= 2; }));
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_subgroup_cancel("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_subgroup_cancel("https");
    }
}

TEST_CASE("Integration - Publish namespace done resets the request stream")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto test_publish_namespace_done = [&](const std::string& protocol_scheme) {
        const auto client = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto& session = client.first;
        const auto& callbacks = client.second;

        TrackNamespace ns(std::vector<std::string>{ "ns", "done" });

        std::promise<TestServer::PublishNamespaceDetails> recv_promise;
        std::future<TestServer::PublishNamespaceDetails> recv_future = recv_promise.get_future();
        server->SetPublishNamespacePromise(std::move(recv_promise));

        std::promise<uint64_t> done_promise;
        std::future<uint64_t> done_future = done_promise.get_future();
        server->SetPublishNamespaceDonePromise(std::move(done_promise));

        // Publish a namespace and wait for it to be accepted.
        const auto handler = PublishNamespaceHandler::Create(ns);
        CHECK_NOTHROW(session->PublishNamespace(handler));
        REQUIRE(recv_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto received = recv_future.get();
        REQUIRE(WaitFor([&handler]() { return handler->GetStatus() == PublishNamespaceHandler::Status::kOk; }));
        const auto request_stream_ids = GetOpenRequestStreamIds(session);
        REQUIRE(request_stream_ids.size() == 1);
        const auto request_stream_id = *request_stream_ids.begin();
        const auto request_id = received.attributes.request_id;

        const auto connection = std::static_pointer_cast<PicoQuicConnection>(session->GetDefaultConnection());
        const auto request_stream = connection->GetStream(request_stream_id);
        REQUIRE(request_stream != nullptr);

        // Done.
        CHECK_NOTHROW(session->PublishNamespaceDone(handler));
        CHECK_EQ(handler->GetStatus(), PublishNamespaceHandler::Status::kNotPublished);
        CHECK_FALSE(handler->GetRequestId().has_value());

        // Request stream reset.
        REQUIRE(WaitFor([&]() { return server->WasStreamReset(request_stream_id).has_value(); }));
        CHECK(server->WasStreamReset(request_stream_id) == true);

        REQUIRE(WaitFor([&] { return callbacks->CheckStreamState(request_stream_id).has_value(); }));
        CHECK(callbacks->CheckStreamState(request_stream_id)->contains(StreamClosedFlag::kReset));
        CHECK(WaitFor([&] { return !request_stream->IsOpen(); }));

        // Callback fires.
        REQUIRE(done_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK_EQ(done_future.get(), request_id);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_publish_namespace_done("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_publish_namespace_done("https");
    }
}

TEST_CASE("Integration - Publish namespace request stream FIN")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    std::promise<std::shared_ptr<Session>> server_session_promise;
    auto server_session_future = server_session_promise.get_future();
    server->SetSessionEstablishedPromise(std::move(server_session_promise));

    auto client = MakeTestClient(session_mgr);
    auto session = client.first;
    auto callbacks = client.second;
    REQUIRE(server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto server_session = server_session_future.get();
    REQUIRE(server_session != nullptr);

    std::promise<TestServer::PublishNamespaceDetails> recv_promise;
    auto recv_future = recv_promise.get_future();
    server->SetPublishNamespacePromise(std::move(recv_promise));

    std::promise<uint64_t> done_promise;
    auto done_future = done_promise.get_future();
    server->SetPublishNamespaceDonePromise(std::move(done_promise));

    const auto handler = PublishNamespaceHandler::Create(TrackNamespace(std::vector<std::string>{ "ns", "fin" }));
    session->PublishNamespace(handler);
    REQUIRE(recv_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto received = recv_future.get();
    REQUIRE(WaitFor([&handler] { return handler->GetStatus() == PublishNamespaceHandler::Status::kOk; }));

    const auto request_stream_ids = GetOpenRequestStreamIds(session);
    REQUIRE(request_stream_ids.size() == 1);
    const auto request_stream_id = *request_stream_ids.begin();
    const auto server_connection = std::static_pointer_cast<PicoQuicConnection>(server_session->GetDefaultConnection());
    REQUIRE(server_connection != nullptr);
    const auto request_stream = server_connection->GetStream(request_stream_id);
    REQUIRE(request_stream != nullptr);

    server_connection->OnStreamClosed(request_stream, StreamClosedFlag::kFin);

    REQUIRE(done_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    CHECK_EQ(done_future.get(), received.attributes.request_id);
    REQUIRE(WaitFor([&] { return server->WasStreamReset(request_stream_id).has_value(); }));
    CHECK(server->WasStreamReset(request_stream_id) == false);
    REQUIRE(WaitFor([&] { return callbacks->CheckStreamState(request_stream_id).has_value(); }));
    CHECK(callbacks->CheckStreamState(request_stream_id)->contains(StreamClosedFlag::kFin));
}

TEST_CASE("Integration - Rejected Fetch closes both request stream directions")
{
    class RejectedFetchHandler final : public FetchTrackHandler
    {
      public:
        explicit RejectedFetchHandler(const FullTrackName& track)
          : FetchTrackHandler(track, 0, { 0, 0 }, { 0, std::nullopt })
        {
        }

        void RequestError(ErrorCode, std::string) override { request_error_received.store(true); }

        std::atomic<bool> request_error_received{ false };
    };

    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, true);

    auto test_fetch = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        FullTrackName ftn;
        ftn.name_space = TrackNamespace({ "namespace" });
        ftn.name = { 1, 2, 3 };
        const auto handler = std::make_shared<RejectedFetchHandler>(ftn);
        session->FetchTrack(handler);

        REQUIRE(WaitFor([&] { return handler->request_error_received.load(); }));
        RequireRequestStreamClosed(session, callbacks, server);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_fetch("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_fetch("https");
    }
    SUBCASE("QMUX")
    {
        test_fetch("qmux");
    }
}

TEST_CASE("Integration - Joining Fetch")
{
    auto session_mgr = MakeTestSessionManager();

    auto server = MakeTestServer(session_mgr);

    auto test_joining_fetch = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const FullTrackName ftn{ TrackNamespace({ "namespace" }), { 1, 2, 3 } };
        const SubscribeTrackHandler::JoiningFetch joining_fetch{
            .priority = 4,
            .group_order = messages::GroupOrder::kAscending,
            .parameters = {},
            .joining_start = 2,
            .absolute = true,
        };
        const auto handler =
          TestSubscribeHandler::Create(ftn, 0, messages::GroupOrder::kDescending, std::monostate{}, joining_fetch);

        std::vector<TestServer::FetchResponseData> cached;
        for (const auto group_id : { 10, 12 }) {
            TestServer::FetchResponseData response{};
            response.headers.group_id = group_id;
            response.headers.object_id = 0;
            response.headers.priority = 5;
            response.payload = { static_cast<std::uint8_t>(group_id) };
            response.headers.payload_length = response.payload.size();
            cached.push_back(response);
        }
        server->SetFetchResponseData(cached);

        std::promise<TestServer::SubscribeDetails> subscribe_promise;
        auto subscribe_future = subscribe_promise.get_future();
        server->SetSubscribePromise(std::move(subscribe_promise));

        std::promise<TestServer::JoiningFetchDetails> fetch_promise;
        auto fetch_future = fetch_promise.get_future();
        server->SetJoiningFetchPromise(std::move(fetch_promise));

        session->SubscribeTrack(handler);

        REQUIRE(subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto subscribe = subscribe_future.get();
        REQUIRE(fetch_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        const auto fetch = fetch_future.get();

        CHECK_EQ(fetch.track_full_name.name_space, ftn.name_space);
        CHECK_EQ(fetch.track_full_name.name, ftn.name);
        CHECK_EQ(fetch.attributes.joining_request_id, subscribe.request_id);
        CHECK_EQ(fetch.attributes.priority, joining_fetch.priority);
        CHECK_EQ(fetch.attributes.group_order, joining_fetch.group_order);
        CHECK_EQ(fetch.attributes.joining_start, joining_fetch.joining_start);
        CHECK_FALSE(fetch.attributes.relative);

        REQUIRE(WaitFor([&handler]() { return handler->GetReceivedCount() == 2; }));
        const auto objects = handler->GetReceivedObjects();
        REQUIRE_EQ(objects.size(), 2);
        CHECK_EQ(objects[0].group_id, 10);
        CHECK_EQ(objects[1].group_id, 12);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_joining_fetch("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_joining_fetch("https");
    }
}

TEST_CASE("Integration - Handlers with no transport")
{
    auto session_mgr = MakeTestSessionManager();
    // Subscribe.
    {
        const auto handler = SubscribeTrackHandler::Create(FullTrackName(), 0, std::nullopt);
        CHECK_THROWS(handler->Pause());
        CHECK_THROWS(handler->Resume());
        CHECK_THROWS(handler->RequestNewGroup());
    }

    // Publish.
    {
        const auto handler = PublishTrackHandler::Create(FullTrackName(), TrackMode::kStream, 0, 0, 0, { 0, 0 });
        ObjectHeaders headers = { .group_id = 0,
                                  .object_id = 0,
                                  .payload_length = 1,
                                  .status = ObjectStatus::kAvailable,
                                  .priority = 0,
                                  .ttl = 100,
                                  .track_mode = TrackMode::kStream,
                                  .extensions = std::nullopt,
                                  .immutable_extensions = std::nullopt };
        const auto status = handler->PublishObject(headers, std::vector<uint8_t>(1));
        CHECK_EQ(status, PublishTrackHandler::PublishObjectStatus::kInternalError);
    }

    // Fetch.
    {
        const auto handler = FetchTrackHandler::Create(FullTrackName(), 0, { 0, 0 }, { 0, std::nullopt });
        CHECK_THROWS(handler->Pause());
        CHECK_THROWS(handler->Resume());
        CHECK_THROWS(handler->RequestNewGroup());
    }
}

TEST_CASE("Group ID Gap")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto test_group_id_gap = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        FullTrackName ftn;
        ftn.name_space = TrackNamespace({ "namespace" });
        ftn.name = { 1, 2, 3 };

        // Pub.
        const auto pub = PublishTrackHandler::Create(ftn, TrackMode::kStream, 0, 0, 500, { 0, 0 });
        session->PublishTrack(pub);

        // Wait for publisher to be ready
        const bool pub_ready = WaitFor([&pub]() { return pub->CanPublish(); });
        CHECK(pub_ready);

        constexpr std::uint64_t expected_gap = 1758273157;

        // TODO: Re-enable when data roundtrip support.
        // Sub.
        // int received = 0;
        // TestSubscribeHandler::ObjectReceivedCallback callback;
        // const auto sub = std::make_shared<TestSubscribeHandler>(ftn, [&received, expected_gap](ObjectHeaders headers,
        // BytesSpan) {
        //     received += 1;
        //     constexpr auto gap_key = static_cast<std::uint64_t>(messages::ExtensionHeaderType::kPriorGroupIdGap);
        //     switch (received) {
        //         case 1: {
        //             // No Gap.
        //             const bool no_gap = !headers.extensions.has_value() || !headers.extensions->contains(gap_key);
        //             CHECK(no_gap);
        //             break;
        //         }
        //         case 2: {
        //             // Gap, group gap should be set.
        //             REQUIRE(headers.extensions.has_value());
        //             REQUIRE(headers.extensions->contains(gap_key));
        //             const auto bytes = headers.extensions->at(gap_key);
        //             std::uint64_t gap;
        //             memcpy(&gap, bytes.data(), bytes.size());
        //             CHECK_EQ(gap, expected_gap);
        //             break;
        //         }
        //         default:
        //             FAIL("Unexpected object received");
        //             break;
        //     }
        // });
        // session->SubscribeTrack(sub);
        // std::this_thread::sleep_for(std::chrono::milliseconds(kDefaultTimeout));

        REQUIRE(pub->CanPublish());
        const auto payload = std::vector<std::uint8_t>(1);
        ObjectHeaders headers{ .group_id = 0, .object_id = 0, .payload_length = payload.size() };
        REQUIRE_EQ(pub->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        headers.group_id = expected_gap + 1;
        REQUIRE_EQ(pub->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        // CHECK_EQ(received, 2);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_group_id_gap("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_group_id_gap("https");
    }
}

TEST_CASE("Qlog Generation")
{
    auto test_qlog = [&](const std::string& protocol_scheme) {
        // Create temporary destination for QLOG files. This is declared ahead of the
        // session manager so that it is torn down after it: Windows refuses to unlink
        // the qlog files while the transports still hold them open.
        const auto temp_dir =
          std::filesystem::temp_directory_path() / ("libquicr_qlog_test_" + std::to_string(GetTestPort()));
        std::filesystem::remove_all(temp_dir);
        std::filesystem::create_directories(temp_dir);
        defer(std::filesystem::remove_all(temp_dir));

        auto session_mgr = MakeTestSessionManager();

        // Enable qlog.
        auto server = MakeTestServer(session_mgr, false, temp_dir.string());
        auto [session, callbacks] = MakeTestClient(session_mgr, true, temp_dir.string(), protocol_scheme);

        // Check that above directory now has the two (server + client) qlog files.
        int qlogs = 0;
        for (const auto& entry : std::filesystem::directory_iterator(temp_dir)) {
            CHECK_EQ(entry.path().extension(), ".qlog");
            if (entry.path().extension() == ".qlog") {
                ++qlogs;
            }
        }
        CHECK_EQ(qlogs, 2);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_qlog("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_qlog("https");
    }
}

TEST_CASE("Integration - Raw Subscribe Tracks")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto test_subscribe_namespace = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        // Set up the prefix namespace we want to subscribe to
        TrackNamespace prefix_namespace(std::vector<std::string>{ "foo", "bar" });

        // Set up promise to capture server-side callback
        std::promise<TestServer::SubscribeNamespaceDetails> server_promise;
        std::future<TestServer::SubscribeNamespaceDetails> server_future = server_promise.get_future();
        server->SetSubscribeNamespacePromise(std::move(server_promise));

        // Set up promise to verify client does NOT receive PUBLISH_NAMESPACE
        std::promise<TrackNamespace> publish_namespace_promise;
        std::future<TrackNamespace> publish_namespace_future = publish_namespace_promise.get_future();
        callbacks->SetPublishNamespaceReceivedPromise(std::move(publish_namespace_promise));

        // Set up promise to verify client does NOT receive PUBLISH
        std::promise<FullTrackName> publish_promise;
        auto publish_future = publish_promise.get_future();
        callbacks->SetPublishReceivedPromise(std::move(publish_promise));

        // Client sends SUBSCRIBE_NAMESPACE
        auto handler = SubscribeNamespaceHandler::Create(prefix_namespace, SubscribeNamespaceHandler::Mode::kTracks);
        CHECK_NOTHROW(session->SubscribeNamespace(handler));

        // Server should receive the SUBSCRIBE_NAMESPACE message
        auto server_status = server_future.wait_for(kDefaultTimeout);
        REQUIRE(server_status == std::future_status::ready);
        const auto& details = server_future.get();
        CHECK_EQ(details.prefix_namespace, prefix_namespace);

        // Client should receive SUBSCRIBE_NAMESPACE_OK from relay
        const bool ns_ok =
          WaitFor([&handler]() { return handler->GetStatus() == SubscribeNamespaceHandler::Status::kOk; });
        CHECK(ns_ok);

        // Client should NOT receive PUBLISH_NAMESPACE because there are no matching namespaces.
        auto publish_namespace_status = publish_namespace_future.wait_for(kNegativeTimeout);
        CHECK(publish_namespace_status == std::future_status::timeout);

        // Client should NOT receive PUBLISH because there are no matching tracks.
        auto publish_status = publish_future.wait_for(kNegativeTimeout);
        CHECK(publish_status == std::future_status::timeout);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_subscribe_namespace("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_subscribe_namespace("https");
    }
}

TEST_CASE("Integration - Subscribe Namespace notifications and fanout")
{
    const auto check_notification = [](const std::string& protocol_scheme,
                                       const TrackNamespace& prefix,
                                       const std::optional<TrackNamespace>& published_namespace,
                                       bool expect_notification) {
        auto session_mgr = MakeTestSessionManager();
        auto server = MakeTestServer(session_mgr);
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        std::promise<TestServer::SubscribeNamespaceDetails> server_promise;
        auto server_future = server_promise.get_future();
        server->SetSubscribeNamespacePromise(std::move(server_promise));

        std::promise<TrackNamespace> publish_promise;
        auto publish_future = publish_promise.get_future();
        callbacks->SetPublishNamespaceReceivedPromise(std::move(publish_promise));

        if (published_namespace) {
            server->AddKnownPublishedNamespace(*published_namespace);
        }

        auto handler = TestSubscribeNamespaceHandler::Create(prefix);
        auto namespace_future = handler->NamespaceFuture();
        session->SubscribeNamespace(handler);

        REQUIRE_EQ(server_future.wait_for(kDefaultTimeout), std::future_status::ready);
        CHECK_EQ(server_future.get().prefix_namespace, prefix);
        REQUIRE(WaitFor([&handler]() { return handler->GetStatus() == SubscribeNamespaceHandler::Status::kOk; }));

        if (expect_notification) {
            REQUIRE_EQ(namespace_future.wait_for(kDefaultTimeout), std::future_status::ready);
            CHECK_EQ(namespace_future.get(), *published_namespace);
        } else {
            CHECK_EQ(namespace_future.wait_for(kNegativeTimeout), std::future_status::timeout);
        }
        CHECK_EQ(publish_future.wait_for(kNegativeTimeout), std::future_status::timeout);
    };

    for (const std::string protocol_scheme : { "moq", "https" }) {
        CAPTURE(protocol_scheme);
        const TrackNamespace prefix(std::vector<std::string>{ "foo", "bar" });
        check_notification(protocol_scheme, prefix, TrackNamespace({ "foo", "bar", "baz" }), true);
        check_notification(protocol_scheme, prefix, prefix, true);
        check_notification(
          protocol_scheme, TrackNamespace(std::vector<std::string>{}), TrackNamespace({ "foo", "bar", "baz" }), true);
        check_notification(protocol_scheme, prefix, TrackNamespace({ "other" }), false);
    }

    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);
    std::promise<std::shared_ptr<Session>> server_session_promise;
    auto server_session_future = server_session_promise.get_future();
    server->SetSessionEstablishedPromise(std::move(server_session_promise));
    auto [client_session, _] = MakeTestClient(session_mgr);
    REQUIRE(server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto server_session = server_session_future.get();

    const TrackNamespace matching_prefix({ "fanout" });
    const TrackNamespace other_prefix({ "other" });
    const TrackNamespace published(std::vector<std::string>{ "fanout", "child" });
    const auto matching = TestSubscribeNamespaceHandler::Create(matching_prefix);
    const auto other = TestSubscribeNamespaceHandler::Create(other_prefix);
    auto namespace_future = matching->NamespaceFuture();
    auto namespace_done_future = matching->NamespaceDoneFuture();
    auto other_future = other->NamespaceFuture();

    client_session->SubscribeNamespace(matching);
    client_session->SubscribeNamespace(other);
    REQUIRE(WaitFor([&] { return matching->GetStatus() == SubscribeNamespaceHandler::Status::kOk; }));
    REQUIRE(WaitFor([&] { return other->GetStatus() == SubscribeNamespaceHandler::Status::kOk; }));

    server_session->SendNamespace(published);
    REQUIRE(namespace_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    CHECK(namespace_future.get() == published);
    CHECK(other_future.wait_for(kNegativeTimeout) == std::future_status::timeout);

    server_session->SendNamespaceDone(published);
    REQUIRE(namespace_done_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    CHECK(namespace_done_future.get() == published);
}

TEST_CASE("Integration - Rejected Subscribe Namespace is removed before later notifications")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);
    server->DeferSubscribeNamespaceReply();
    std::promise<std::shared_ptr<Session>> server_session_promise;
    auto server_session_future = server_session_promise.get_future();
    server->SetSessionEstablishedPromise(std::move(server_session_promise));
    auto [client_session, _] = MakeTestClient(session_mgr);
    REQUIRE(server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto server_session = server_session_future.get();

    const TrackNamespace prefix({ "rejected" });
    const auto handler = TestSubscribeNamespaceHandler::Create(prefix);
    auto namespace_future = handler->NamespaceFuture();
    client_session->SubscribeNamespace(handler);
    REQUIRE(WaitFor([&] { return server->HasDeferredSubscribeNamespaceReply(); }));

    server->RejectDeferredSubscribeNamespace(RequestErrorCode::kInternalError, "Rejected");
    REQUIRE(WaitFor([&] { return handler->GetStatus() == SubscribeNamespaceHandler::Status::kError; }));

    server_session->SendNamespace(TrackNamespace(std::vector<std::string>{ "rejected", "late" }));
    CHECK(namespace_future.wait_for(kNegativeTimeout) == std::future_status::timeout);
}

TEST_CASE("Integration - Unsubscribe Namespace removes notification fanout")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);
    std::promise<std::shared_ptr<Session>> server_session_promise;
    auto server_session_future = server_session_promise.get_future();
    server->SetSessionEstablishedPromise(std::move(server_session_promise));
    auto [client_session, _] = MakeTestClient(session_mgr);
    REQUIRE(server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto server_session = server_session_future.get();

    const TrackNamespace prefix({ "unsubscribe" });
    const auto handler = TestSubscribeNamespaceHandler::Create(prefix);
    auto namespace_future = handler->NamespaceFuture();
    client_session->SubscribeNamespace(handler);
    REQUIRE(WaitFor([&] { return handler->GetStatus() == SubscribeNamespaceHandler::Status::kOk; }));

    std::promise<TrackNamespace> unsubscribe_promise;
    auto unsubscribe_future = unsubscribe_promise.get_future();
    server->SetUnsubscribeNamespacePromise(std::move(unsubscribe_promise));
    client_session->UnsubscribeNamespace(handler);
    REQUIRE(unsubscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    CHECK(unsubscribe_future.get() == prefix);

    server_session->SendNamespace(TrackNamespace(std::vector<std::string>{ "unsubscribe", "late" }));
    CHECK(namespace_future.wait_for(kNegativeTimeout) == std::future_status::timeout);
}

TEST_CASE("Integration - Subscribe Namespace request closure removes notification fanout")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);
    std::promise<std::shared_ptr<Session>> server_session_promise;
    auto server_session_future = server_session_promise.get_future();
    server->SetSessionEstablishedPromise(std::move(server_session_promise));
    auto [client_session, _] = MakeTestClient(session_mgr);
    REQUIRE(server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto server_session = server_session_future.get();

    const TrackNamespace prefix({ "closed" });
    const auto handler = TestSubscribeNamespaceHandler::Create(prefix);
    auto namespace_future = handler->NamespaceFuture();
    client_session->SubscribeNamespace(handler);
    REQUIRE(WaitFor([&] { return handler->GetStatus() == SubscribeNamespaceHandler::Status::kOk; }));

    std::promise<TrackNamespace> unsubscribe_promise;
    auto unsubscribe_future = unsubscribe_promise.get_future();
    server->SetUnsubscribeNamespacePromise(std::move(unsubscribe_promise));
    const auto request_stream_ids = GetOpenRequestStreamIds(server_session);
    REQUIRE(request_stream_ids.size() == 1);
    const auto connection = std::static_pointer_cast<PicoQuicConnection>(server_session->GetDefaultConnection());
    const auto request_stream = connection->GetStream(*request_stream_ids.begin());
    REQUIRE(request_stream != nullptr);
    connection->OnStreamClosed(request_stream, StreamClosedFlag::kFin);
    REQUIRE(unsubscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    CHECK(unsubscribe_future.get() == prefix);

    server_session->SendNamespace(TrackNamespace(std::vector<std::string>{ "closed", "late" }));
    CHECK(namespace_future.wait_for(kNegativeTimeout) == std::future_status::timeout);
}

TEST_CASE("Integration - Subscribe Tracks with matching track")
{

    auto test_matching_track = [&](const std::string& protocol_scheme) {
        auto session_mgr = MakeTestSessionManager();

        auto server = MakeTestServer(session_mgr);

        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        // Track.
        TrackNamespace prefix_namespace(std::vector<std::string>{ "foo", "bar" });

        // Existing track.
        const FullTrackName existing_track{ prefix_namespace, { 0x01 } };
        const auto existing_track_hash = TrackHash(existing_track);

        // Set up promise to verify client received matching PUBLISH_NAMESPACE.
        std::promise<FullTrackName> publish_promise;
        auto publish_future = publish_promise.get_future();

        // TODO: Validate full attribute round-trip.
        server->AddKnownPublishedTrack(existing_track, std::nullopt, {});
        callbacks->SetPublishReceivedPromise(std::move(publish_promise));

        // Set up promise to verify server gets accepted publish.
        std::promise<FullTrackName> publish_ok_promise;
        auto publish_ok_future = publish_ok_promise.get_future();
        server->SetPublishAcceptedPromise(std::move(publish_ok_promise));

        // SUBSCRIBE_NAMESPACE to prefix.
        CHECK_NOTHROW(session->SubscribeNamespace(
          SubscribeNamespaceHandler::Create(prefix_namespace, SubscribeNamespaceHandler::Mode::kTracks)));

        // Client should receive matched PUBLISH for existing track.
        auto publish_status = publish_future.wait_for(kDefaultTimeout);
        REQUIRE(publish_status == std::future_status::ready);
        const auto& received_name = publish_future.get();
        CHECK_EQ(received_name.name_space, existing_track.name_space);
        CHECK_EQ(received_name.name, existing_track.name);

        // Client accepts, server should receive PUBLISH_OK (wired to SubscribeReceived).
        auto publish_ok_status = publish_ok_future.wait_for(kDefaultTimeout);
        REQUIRE(publish_ok_status == std::future_status::ready);
        const auto& received_publish_ok = publish_ok_future.get();
        CHECK_EQ(received_publish_ok.name_space, existing_track.name_space);
        CHECK_EQ(received_publish_ok.name, existing_track.name);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_matching_track("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_matching_track("https");
    }
}

TEST_CASE("Integration - Subscribe Tracks with ongoing match")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 4);

    auto test_ongoing_match = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        // Track.
        TrackNamespace prefix_namespace(std::vector<std::string>{ "foo", "bar" });

        // Existing track.
        FullTrackName existing_track;
        existing_track.name_space = prefix_namespace;
        existing_track.name = { 0x01 };

        // Set up promise to verify client received matching PUBLISH_NAMESPACE.
        std::promise<FullTrackName> publish_promise;
        auto publish_future = publish_promise.get_future();
        callbacks->SetPublishReceivedPromise(std::move(publish_promise));

        // Set up promise to verify server gets accepted publish.
        std::promise<FullTrackName> publish_ok_promise;
        auto publish_ok_future = publish_ok_promise.get_future();
        server->SetPublishAcceptedPromise(std::move(publish_ok_promise));

        // SUBSCRIBE_NAMESPACE to prefix.
        auto ns_handler = SubscribeNamespaceHandler::Create(prefix_namespace, SubscribeNamespaceHandler::Mode::kTracks);
        CHECK_NOTHROW(session->SubscribeNamespace(ns_handler));

        // Wait for the subscription to be confirmed before the PUBLISH arrives.
        const bool ns_ok =
          WaitFor([&ns_handler]() { return ns_handler->GetStatus() == SubscribeNamespaceHandler::Status::kOk; });
        REQUIRE(ns_ok);
        const auto publish = PublishTrackHandler::Create(existing_track, TrackMode::kStream, 10, 10, 5000, { 0, 0 });
        publisher->PublishTrack(publish);

        // Client should receive matched PUBLISH for existing track.
        auto publish_status = publish_future.wait_for(kDefaultTimeout);
        REQUIRE(publish_status == std::future_status::ready);
        const auto& received_name = publish_future.get();
        CHECK_EQ(received_name.name_space, existing_track.name_space);
        CHECK_EQ(received_name.name, existing_track.name);

        // Client accepts, server should receive PUBLISH_OK (wired to SubscribeReceived).
        auto publish_ok_status = publish_ok_future.wait_for(kDefaultTimeout);
        REQUIRE(publish_ok_status == std::future_status::ready);
        const auto& received_publish_ok = publish_ok_future.get();
        CHECK_EQ(received_publish_ok.name_space, existing_track.name_space);
        CHECK_EQ(received_publish_ok.name, existing_track.name);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_ongoing_match("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_ongoing_match("https");
    }
}

TEST_CASE("Integration - Subscribe Tracks with non-matching namespace")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto test_non_matching = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        // Target namespace.
        TrackNamespace prefix_namespace(std::vector<std::string>{ "foo", "bar" });
        TrackNamespace non_match({ "baz" });

        // Set up promise to verify client received matching PUBLISH_NAMESPACE.
        std::promise<TrackNamespace> publish_namespace_promise;
        std::future<TrackNamespace> publish_namespace_future = publish_namespace_promise.get_future();
        server->AddKnownPublishedNamespace(non_match);
        callbacks->SetPublishNamespaceReceivedPromise(std::move(publish_namespace_promise));

        // SUBSCRIBE_NAMESPACE to prefix.
        CHECK_NOTHROW(session->SubscribeNamespace(
          SubscribeNamespaceHandler::Create(prefix_namespace, SubscribeNamespaceHandler::Mode::kTracks)));

        // Client should NOT receive PUBLISH_NAMESPACE.
        auto publish_namespace_status = publish_namespace_future.wait_for(kNegativeTimeout);
        REQUIRE(publish_namespace_status == std::future_status::timeout);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_non_matching("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_non_matching("https");
    }
}

TEST_CASE("Integration - Announce Flow")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    auto test_announce = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        // Create a track with announce enabled.
        const TrackNamespace prefix(std::vector<std::string>{ "test", "namespace" });
        auto ns_handler = PublishNamespaceHandler::Create(prefix);

        // Set up promise to capture server receiving PUBLISH_NAMESPACE.
        std::promise<TestServer::PublishNamespaceDetails> server_promise;
        std::future<TestServer::PublishNamespaceDetails> server_future = server_promise.get_future();
        server->SetPublishNamespacePromise(std::move(server_promise));

        // Publish with announce, PUBLISH_NAMESPACE sent.
        CHECK_NOTHROW(session->PublishNamespace(ns_handler));

        // Server should receive the PUBLISH_NAMESPACE for the namespace.
        auto server_status = server_future.wait_for(kDefaultTimeout);
        REQUIRE_EQ(server_status, std::future_status::ready);

        // Verify the publish track handler transitions to kNoSubscribers (PUBLISH_NAMESPACE_OK).
        const bool ns_ok =
          WaitFor([&ns_handler]() { return ns_handler->GetStatus() == PublishNamespaceHandler::Status::kOk; });
        CHECK(ns_ok);

        const std::string name = "test";
        const FullTrackName ftn{ prefix, quicr::Bytes{ name.begin(), name.end() } };

        std::weak_ptr<PublishTrackHandler> w_pub_handler;
        auto pub_h = TestPublishTrackHandler::Create(ftn, TrackMode::kStream, 1, 1, 5000, { 0, 0 });
        REQUIRE_NOTHROW(w_pub_handler = pub_h);

        session->PublishTrack(pub_h);

        auto pub_handler = w_pub_handler.lock();
        REQUIRE_NE(pub_handler, nullptr);

        CHECK_EQ(pub_handler->GetStatus(), PublishTrackHandler::Status::kPendingPublishOk);

        const bool pub_ok =
          WaitFor([&pub_handler]() { return pub_handler->GetStatus() == PublishTrackHandler::Status::kOk; });
        CHECK(pub_ok);
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_announce("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_announce("https");
    }
}

TEST_CASE("Integration - Client serves a subscribe from SubscribeReceived")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr);

    std::promise<std::shared_ptr<Session>> server_session_promise;
    auto server_session_future = server_session_promise.get_future();
    server->SetSessionEstablishedPromise(std::move(server_session_promise));

    auto [session, callbacks] = MakeTestClient(session_mgr);
    REQUIRE(server_session_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto server_session = server_session_future.get();
    REQUIRE(server_session != nullptr);

    std::promise<std::shared_ptr<PublishTrackHandler>> subscribe_received_promise;
    auto subscribe_received_future = subscribe_received_promise.get_future();
    callbacks->SetSubscribeReceivedPromise(std::move(subscribe_received_promise));

    // The client has no handler for the track until its callback binds one.
    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "client", "on-demand" }), { 1 } };
    const auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
    server_session->SubscribeTrack(subscribe_handler);

    REQUIRE(subscribe_received_future.wait_for(kDefaultTimeout) == std::future_status::ready);
    const auto publish_handler = subscribe_received_future.get();
    REQUIRE(WaitFor([&] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    const Bytes payload{ 1, 2, 3 };
    const ObjectHeaders headers{ .group_id = 0, .object_id = 0, .payload_length = payload.size() };
    REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
    REQUIRE(WaitFor([&] { return subscribe_handler->GetReceivedCount() == 1; }));
    CHECK_EQ(subscribe_handler->GetReceivedObjects().front().data, payload);
}

class TestFetchTrackHandler final : public FetchTrackHandler
{
  public:
    struct ReceivedObject
    {
        const ObjectHeaders headers;
        const std::vector<uint8_t> payload;
    };

    TestFetchTrackHandler(const FullTrackName& full_track_name,
                          const std::uint8_t priority,
                          const messages::Location& start_location,
                          const messages::FetchEndLocation& end_location,
                          const messages::GroupOrder group_order = messages::GroupOrder::kAscending)
      : FetchTrackHandler(full_track_name, priority, start_location, end_location, group_order)
    {
    }

    static std::shared_ptr<TestFetchTrackHandler> Create(
      const FullTrackName& full_track_name,
      const std::uint8_t priority,
      const messages::Location& start_location,
      const messages::FetchEndLocation& end_location,
      const messages::GroupOrder group_order = messages::GroupOrder::kAscending)
    {
        return std::make_shared<TestFetchTrackHandler>(
          full_track_name, priority, start_location, end_location, group_order);
    }

    void ObjectReceived(const ObjectHeaders& headers,
                        BytesSpan data,
                        std::optional<messages::StreamHeaderProperties>) override
    {
        std::lock_guard lock(mutex_);
        received_objects_.push_back(
          ReceivedObject{ .headers = headers, .payload = std::vector<uint8_t>(data.begin(), data.end()) });
    }

    std::vector<ReceivedObject> GetReceivedObjects()
    {
        std::lock_guard lock(mutex_);
        return received_objects_;
    }

    std::size_t GetReceivedCount()
    {
        std::lock_guard lock(mutex_);
        return received_objects_.size();
    }

  private:
    std::mutex mutex_;
    std::vector<ReceivedObject> received_objects_;
};

TEST_CASE("Integration - Fetch object roundtrip")
{
    auto session_mgr = MakeTestSessionManager();

    auto server = MakeTestServer(session_mgr, true);
    auto test_fetch_roundtrip = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        FullTrackName ftn;
        ftn.name_space = TrackNamespace(std::vector<std::string>{ "test", "namespace" });
        ftn.name = { 1, 2, 3 };

        std::vector<TestServer::FetchResponseData> cached(6);
        cached[0].headers = { .group_id = 100,
                              .object_id = 0,
                              .subgroup_id = 0,
                              .payload_length = 1,
                              .priority = 4,
                              .track_mode = TrackMode::kStream };
        cached[0].payload = { 0 };
        cached[1].headers = cached[0].headers;
        cached[1].headers.object_id = 1;
        cached[1].payload = { 1 };
        cached[2].headers = { .group_id = 100,
                              .object_id = 3,
                              .subgroup_id = 1,
                              .payload_length = 0,
                              .priority = 9,
                              .track_mode = TrackMode::kStream };
        cached[3].headers = { .group_id = 102,
                              .object_id = 0,
                              .subgroup_id = 1,
                              .payload_length = 1,
                              .priority = 9,
                              .track_mode = TrackMode::kStream };
        cached[3].payload = { 2 };
        cached[4].headers = { .group_id = 102,
                              .object_id = 1,
                              .subgroup_id = 0,
                              .payload_length = 1,
                              .priority = 2,
                              .track_mode = TrackMode::kDatagram };
        cached[4].payload = { 3 };
        cached[5].headers = { .group_id = 103,
                              .object_id = 0,
                              .subgroup_id = 3,
                              .payload_length = 1,
                              .priority = 4,
                              .track_mode = TrackMode::kStream,
                              .extensions = Extensions{ { 1, { { 0xAA } } } } };
        cached[5].payload = { 4 };

        server->SetFetchResponseData(cached);

        auto fetch_handler = TestFetchTrackHandler::Create(ftn, 4, { 100, 0 }, { 103, std::nullopt });

        session_mgr.AddHandler(session, fetch_handler);

        REQUIRE(WaitFor([&fetch_handler]() { return fetch_handler->GetStatus() == FetchTrackHandler::Status::kOk; }));

        // Wait for all objects to be received
        const auto expected_count = cached.size();
        const bool all_received =
          WaitFor([&fetch_handler, expected_count]() { return fetch_handler->GetReceivedCount() >= expected_count; },
                  std::chrono::milliseconds(3000));
        REQUIRE_EQ(fetch_handler->GetReceivedCount(), expected_count);
        REQUIRE(all_received);

        const auto received_objects = fetch_handler->GetReceivedObjects();
        CHECK_EQ(received_objects.size(), expected_count);
        for (std::size_t i = 0; i < received_objects.size(); ++i) {
            const auto& received = received_objects[i];
            const auto& expected = cached[i];
            CHECK_EQ(received.headers.group_id, expected.headers.group_id);
            CHECK_EQ(received.headers.subgroup_id, expected.headers.subgroup_id);
            CHECK_EQ(received.headers.object_id, expected.headers.object_id);
            CHECK_EQ(received.headers.status, ObjectStatus::kAvailable);
            CHECK_EQ(received.headers.priority, expected.headers.priority);
            CHECK_EQ(received.headers.track_mode, expected.headers.track_mode);
            CHECK_EQ(received.headers.extensions, expected.headers.extensions);
            CHECK_EQ(received.payload, expected.payload);
        }

        session_mgr.RemoveHandler(session, fetch_handler);
        CHECK_FALSE(fetch_handler->IsRegistered());
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_fetch_roundtrip("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_fetch_roundtrip("https");
    }
    SUBCASE("QMUX")
    {
        test_fetch_roundtrip("qmux");
    }
}

TEST_CASE("Integration - Subgroup and Stream Testing")
{
    auto session_mgr = MakeTestSessionManager();

    // Server needs to support 2 connections (subscriber + publisher)
    auto server = MakeTestServer(session_mgr, true, std::nullopt, 2);

    auto test_subgroups = [&](const std::string& protocol_scheme) {
        // Create subscriber and publisher clients
        auto [subscriber_session, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [publisher_session, __] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        // Track configuration
        FullTrackName ftn;
        ftn.name_space = TrackNamespace(std::vector<std::string>{ "test", "subgroups" });
        ftn.name = { 0x01, 0x02, 0x03 };

        // Constants for test
        constexpr std::size_t num_groups = 2;
        constexpr std::size_t num_subgroups = 3;
        constexpr std::size_t messages_per_phase = 10;

        // Message totals per subgroup (all subgroups run simultaneously each phase):
        // - Subgroup 0: 10 messages (runs in phase 1 only, then closes)
        // - Subgroup 1: 20 messages (runs in phases 1 and 2, then closes)
        // - Subgroup 2: 30 messages (runs in phases 1, 2, and 3, then closes with end_of_group)
        // Per group total: 10 + 20 + 30 = 60
        // Total for 2 groups: 120
        constexpr std::size_t subgroup_0_messages = messages_per_phase;     // 10
        constexpr std::size_t subgroup_1_messages = messages_per_phase * 2; // 20
        constexpr std::size_t subgroup_2_messages = messages_per_phase * 3; // 30
        constexpr std::size_t messages_per_group =
          subgroup_0_messages + subgroup_1_messages + subgroup_2_messages;      // 60
        constexpr std::size_t total_messages = num_groups * messages_per_group; // 120

        // Create subscribe handler that tracks received objects
        auto sub_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);

        // Set up promise for subscriber receiving all messages
        std::promise<void> all_received_promise;
        auto all_received_future = all_received_promise.get_future();
        sub_handler->SetObjectCountPromise(total_messages, std::move(all_received_promise));

        // Subscribe to the track
        subscriber_session->SubscribeTrack(sub_handler);

        // Wait for subscription to be ready
        const bool sub_ready =
          WaitFor([&sub_handler]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; });
        REQUIRE(sub_ready);

        // Create publisher with stream mode (explicit subgroup ID)
        auto pub_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 1000, { 0, 0 });
        publisher_session->PublishTrack(pub_handler);

        // Wait for publisher to be ready
        const bool pub_ready = WaitFor([&pub_handler]() { return pub_handler->CanPublish(); });
        REQUIRE(pub_ready);

        // Helper to publish an object
        auto publish_object = [&](uint64_t group_id, uint64_t subgroup_id, uint64_t object_id) {
            std::vector<uint8_t> payload = { static_cast<uint8_t>(group_id),
                                             static_cast<uint8_t>(subgroup_id),
                                             static_cast<uint8_t>(object_id) };
            payload.resize(100);

            ObjectHeaders headers = { .group_id = group_id,
                                      .object_id = object_id,
                                      .subgroup_id = subgroup_id,
                                      .payload_length = payload.size(),
                                      .status = ObjectStatus::kAvailable,
                                      .priority = 3,
                                      .ttl = 1000,
                                      .track_mode = TrackMode::kStream,
                                      .extensions = std::nullopt,
                                      .immutable_extensions = std::nullopt };

            auto status = pub_handler->PublishObject(headers, payload);
            REQUIRE_EQ(status, PublishTrackHandler::PublishObjectStatus::kOk);
        };

        // Track object IDs per group+subgroup
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> next_object_id;
        for (uint64_t group = 0; group < num_groups; ++group) {
            for (uint64_t subgroup = 0; subgroup < num_subgroups; ++subgroup) {
                next_object_id[{ group, subgroup }] = 0;
            }
        }

        // Helper to get and increment object ID for a group+subgroup
        auto get_next_obj_id = [&](uint64_t group, uint64_t subgroup) -> uint64_t {
            return next_object_id[{ group, subgroup }]++;
        };

        // ================================================================================
        // Phase 1: Publish 10 messages to ALL subgroups (0, 1, 2) in both groups
        // Then close subgroup 0 with end_of_subgroup
        // After phase 1:
        //   - Subgroup 0: 10 messages (closed)
        //   - Subgroup 1: 10 messages (still open)
        //   - Subgroup 2: 10 messages (still open)
        // ================================================================================
        for (uint64_t msg = 0; msg < messages_per_phase; ++msg) {
            bool is_last_in_phase = (msg == messages_per_phase - 1);

            for (uint64_t group = 0; group < num_groups; ++group) {
                for (uint64_t subgroup = 0; subgroup < num_subgroups; ++subgroup) {
                    publish_object(group, subgroup, get_next_obj_id(group, subgroup));

                    if (is_last_in_phase && (subgroup == 0)) {
                        pub_handler->EndSubgroup(group, subgroup, true);
                    }
                }
            }
        }

        // Wait for all 6 subgroups to be started (2 groups × 3 subgroups)
        const bool subgroups_started = WaitFor([&sub_handler]() { return sub_handler->GetActiveSubgroupCount() >= 4; },
                                               std::chrono::milliseconds(1000));
        INFO("Active subgroups after publishing phase 1: ", sub_handler->GetActiveSubgroupCount());
        CHECK(subgroups_started);

        // Verify subgroup 0 is closed (4 subgroups remain)
        const bool subgroup0_closed = WaitFor([&sub_handler]() { return sub_handler->GetActiveSubgroupCount() <= 4; },
                                              std::chrono::milliseconds(1000));
        INFO("Active subgroups after phase 1 (subgroup 0 closed): ", sub_handler->GetActiveSubgroupCount());
        CHECK(subgroup0_closed);

        // ================================================================================
        // Phase 2: Publish 10 more messages to subgroups 1 and 2 in both groups
        // Then close subgroup 1 with end_of_subgroup
        // After phase 2:
        //   - Subgroup 0: 10 messages (already closed)
        //   - Subgroup 1: 20 messages (closed)
        //   - Subgroup 2: 20 messages (still open)
        // ================================================================================
        for (uint64_t msg = 0; msg < messages_per_phase; ++msg) {
            bool is_last_in_phase = (msg == messages_per_phase - 1);

            for (uint64_t group = 0; group < num_groups; ++group) {
                for (uint64_t subgroup = 1; subgroup < num_subgroups; ++subgroup) {
                    publish_object(group, subgroup, get_next_obj_id(group, subgroup));

                    if (is_last_in_phase && (subgroup == 1)) {
                        pub_handler->EndSubgroup(group, subgroup, true);
                    }
                }
            }
        }

        // Verify subgroup 1 is closed (2 subgroups remain - subgroup 2 in both groups)
        const bool subgroup1_closed = WaitFor([&sub_handler]() { return sub_handler->GetActiveSubgroupCount() <= 2; },
                                              std::chrono::milliseconds(1000));
        INFO("Active subgroups after phase 2 (subgroup 1 closed): ", sub_handler->GetActiveSubgroupCount());
        CHECK(subgroup1_closed);

        // ================================================================================
        // Phase 3: Publish 10 more messages to subgroup 2 in both groups
        // Then close subgroup 2 with end_of_subgroup AND end_of_group
        // After phase 3:
        //   - Subgroup 0: 10 messages (already closed)
        //   - Subgroup 1: 20 messages (already closed)
        //   - Subgroup 2: 30 messages (closed with end_of_group)
        // ================================================================================
        for (uint64_t msg = 0; msg < messages_per_phase; ++msg) {
            bool is_last_in_phase = (msg == messages_per_phase - 1);

            for (uint64_t group = 0; group < num_groups; ++group) {
                uint64_t subgroup = 2;

                publish_object(group, subgroup, get_next_obj_id(group, subgroup));

                if (is_last_in_phase) {
                    pub_handler->EndSubgroup(group, subgroup, true);
                }
            }
        }

        // Wait for all subgroups to be closed
        const bool all_closed = WaitFor([&sub_handler]() { return sub_handler->GetActiveSubgroupCount() == 0; },
                                        std::chrono::milliseconds(1000));
        INFO("Active subgroups after phase 3 (all closed): ", sub_handler->GetActiveSubgroupCount());
        CHECK(all_closed);

        // Wait for all messages to be received
        auto receive_status = all_received_future.wait_for(std::chrono::milliseconds(3000));
        REQUIRE(receive_status == std::future_status::ready);

        // Verify total received count
        const auto received_objects = sub_handler->GetReceivedObjects();
        INFO("Total messages received: ", received_objects.size(), ", expected: ", total_messages);
        CHECK_EQ(received_objects.size(), total_messages);

        // Verify we received messages from all groups and subgroups
        std::map<uint64_t, std::map<uint64_t, std::size_t>> counts_by_group_subgroup;
        for (const auto& obj : received_objects) {
            counts_by_group_subgroup[obj.group_id][obj.subgroup_id]++;
        }

        // Should have received from 2 groups
        CHECK_EQ(counts_by_group_subgroup.size(), num_groups);

        for (uint64_t group = 0; group < num_groups; ++group) {
            // Should have received from 3 subgroups per group
            CHECK_EQ(counts_by_group_subgroup[group].size(), num_subgroups);

            // Verify per-subgroup message counts
            // Subgroup 0: ran for 1 phase = 10 messages
            INFO(
              "Group ", group, " subgroup 0: ", counts_by_group_subgroup[group][0], " expected: ", subgroup_0_messages);
            CHECK_EQ(counts_by_group_subgroup[group][0], subgroup_0_messages);

            // Subgroup 1: ran for 2 phases = 20 messages
            INFO(
              "Group ", group, " subgroup 1: ", counts_by_group_subgroup[group][1], " expected: ", subgroup_1_messages);
            CHECK_EQ(counts_by_group_subgroup[group][1], subgroup_1_messages);

            // Subgroup 2: ran for 3 phases = 30 messages
            INFO(
              "Group ", group, " subgroup 2: ", counts_by_group_subgroup[group][2], " expected: ", subgroup_2_messages);
            CHECK_EQ(counts_by_group_subgroup[group][2], subgroup_2_messages);
        }

        INFO("Successfully verified ", total_messages, " messages:");
        INFO("  - Per group: ", messages_per_group, " messages");
        INFO("  - Subgroup 0: ", subgroup_0_messages, " messages (ran 1 phase)");
        INFO("  - Subgroup 1: ", subgroup_1_messages, " messages (ran 2 phases)");
        INFO("  - Subgroup 2: ", subgroup_2_messages, " messages (ran 3 phases)");
    };

    auto test_stream_roundtrip = [&](const std::string& protocol_scheme, const std::string& subscriber_scheme = "") {
        auto [publisher, publisher_callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [subscriber, subscriber_callbacks] = MakeTestClient(
          session_mgr, true, std::nullopt, subscriber_scheme.empty() ? protocol_scheme : subscriber_scheme);

        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "stream", "roundtrip" }), { 1 } };
        auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 5000, { 0, 0 });
        publisher->PublishTrack(publish_handler);
        REQUIRE(WaitFor([&publish_handler]() { return publish_handler->CanPublish(); }));

        auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(WaitFor(
          [&subscribe_handler]() { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        constexpr std::uint64_t object_count = 5;
        const Extensions extensions{ { 1, { { 0xAA, 0xBB } } } };
        for (std::uint64_t i = 0; i < object_count; ++i) {
            const Bytes payload = Bytes(40'000, static_cast<std::uint8_t>(i));
            const ObjectHeaders headers{ .group_id = 10 + i,
                                         .object_id = 20 + i,
                                         .payload_length = payload.size(),
                                         .status = ObjectStatus::kAvailable,
                                         .priority = static_cast<std::uint8_t>(7 + i),
                                         .ttl = 5000,
                                         .track_mode = TrackMode::kStream,
                                         .extensions = extensions };
            REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        }

        REQUIRE(WaitFor([&subscribe_handler]() { return subscribe_handler->GetReceivedCount() == object_count; }));
        const auto objects = subscribe_handler->GetReceivedObjects();
        REQUIRE_EQ(objects.size(), object_count);
        for (std::size_t i = 0; i < objects.size(); ++i) {
            const auto it = std::find_if(
              objects.begin(), objects.end(), [i](const auto& object) { return object.object_id == 20 + i; });
            REQUIRE(it != objects.end());
            const auto& object = *it;
            CHECK_EQ(object.group_id, 10 + i);
            CHECK_EQ(object.object_id, 20 + i);
            CHECK_EQ(object.status, ObjectStatus::kAvailable);
            CHECK_EQ(object.priority, std::optional<std::uint8_t>{ static_cast<std::uint8_t>(7 + i) });
            CHECK_EQ(object.track_mode, TrackMode::kStream);
            CHECK_EQ(object.extensions, extensions);
            CHECK_EQ(object.data, Bytes(40'000, static_cast<std::uint8_t>(i)));
        }
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_subgroups("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_subgroups("https");
    }
    SUBCASE("QMUX")
    {
        test_subgroups("qmux");
    }
    SUBCASE("QMUX large stream objects")
    {
        test_stream_roundtrip("qmux");
    }
    SUBCASE("QMUX publisher QUIC subscriber")
    {
        test_stream_roundtrip("qmux", "moq");
    }
}

TEST_CASE("Integration - Small data callbacks assemble")
{
    auto session_mgr = MakeTestSessionManager();

    // Create with 1 byte window.
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2, 1);
    auto [subscriber, _] = MakeTestClient(session_mgr);
    auto [publisher, __] = MakeTestClient(session_mgr);

    // Pub.
    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "small", "callbacks" }), { 1 } };
    auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 5000, { 0, 0 });
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler] { return publish_handler->CanPublish(); }));

    // Sub.
    auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
    std::promise<void> received_promise;
    auto received_future = received_promise.get_future();
    subscribe_handler->SetObjectCountPromise(1, std::move(received_promise));
    subscriber->SubscribeTrack(subscribe_handler);
    REQUIRE(
      WaitFor([&subscribe_handler] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    // Roundtrip.
    const std::vector<std::uint8_t> payload(64, 0x5a);
    const ObjectHeaders headers{ .group_id = 0,
                                 .object_id = 0,
                                 .subgroup_id = 0,
                                 .payload_length = payload.size(),
                                 .status = ObjectStatus::kAvailable,
                                 .priority = 3,
                                 .ttl = 5000,
                                 .track_mode = TrackMode::kStream };
    REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
    CHECK(received_future.wait_for(kDefaultTimeout) == std::future_status::ready);
}

TEST_CASE("Integration - A forwarding subscriber is given subgroup bytes rather than objects")
{
    auto session_mgr = MakeTestSessionManager();

    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);
    auto [subscriber, _] = MakeTestClient(session_mgr);
    auto [publisher, __] = MakeTestClient(session_mgr);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "forward", "bytes" }), { 1 } };

    auto subscribe_handler = TestForwardingSubscribeHandler::Create(ftn, 3);
    subscriber->SubscribeTrack(subscribe_handler);
    REQUIRE(
      WaitFor([&subscribe_handler] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 10'000, { 0, 0 });
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler] { return publish_handler->CanPublish(); }));

    const auto publish = [&publish_handler](std::uint64_t object_id, messages::SubgroupIdType mode) {
        const std::vector<std::uint8_t> payload(16, static_cast<std::uint8_t>(object_id));
        const ObjectHeaders headers{ .group_id = 0,
                                     .object_id = object_id,
                                     .subgroup_id = 4,
                                     .payload_length = payload.size(),
                                     .status = ObjectStatus::kAvailable,
                                     .priority = 3,
                                     .ttl = 10'000,
                                     .track_mode = TrackMode::kStream };
        std::optional<messages::StreamHeaderProperties> stream_mode;
        if (object_id == 0) {
            stream_mode.emplace(true, mode, false, false, true);
        }
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload, stream_mode),
                   PublishTrackHandler::PublishObjectStatus::kOk);
    };

    for (std::uint64_t object_id = 0; object_id < 3; ++object_id) {
        publish(object_id, messages::SubgroupIdType::kExplicit);
    }

    REQUIRE(WaitFor([&subscribe_handler] { return subscribe_handler->GetSubgroupCount() == 1; }));

    // The bytes handed over are the objects as they were sent, so what they are passed to reads
    // the same objects back out of them using only the framing reported alongside.
    REQUIRE(WaitFor([&subscribe_handler] {
        const auto subgroups = subscribe_handler->GetSubgroups();
        return !subgroups.empty() && DecodeForwardedObjects(subgroups.front()).size() == 3;
    }));

    {
        const auto subgroups = subscribe_handler->GetSubgroups();
        REQUIRE_EQ(subgroups.size(), 1);

        const auto& subgroup = subgroups.front();
        CHECK_EQ(subgroup.group_id, 0);
        CHECK_EQ(subgroup.subgroup_id, 4);
        CHECK_EQ(subgroup.priority, 3);
        CHECK_EQ(subgroup.properties.subgroup_id_mode, messages::SubgroupIdType::kExplicit);

        const auto payloads = DecodeForwardedObjects(subgroup);
        REQUIRE_EQ(payloads.size(), 3);
        for (std::size_t i = 0; i < payloads.size(); ++i) {
            CHECK_EQ(payloads[i], std::vector<std::uint8_t>(16, static_cast<std::uint8_t>(i)));
        }
    }

    // Nothing decodes objects on this handler's behalf, which is the point of it.
    CHECK_EQ(subscribe_handler->GetObjectCount(), 0);

    // Closing the subgroup ends it, so a relay knows to close the one it is publishing.
    publish_handler->EndSubgroup(0, 4, true);
    CHECK(WaitFor([&subscribe_handler] {
        const auto subgroups = subscribe_handler->GetSubgroups();
        return !subgroups.empty() && subgroups.front().ended;
    }));
    CHECK_FALSE(subscribe_handler->GetSubgroups().front().reset);
}

TEST_CASE("Integration - A forwarded subgroup framed from its first object is still named")
{
    auto session_mgr = MakeTestSessionManager();

    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);
    auto [subscriber, _] = MakeTestClient(session_mgr);
    auto [publisher, __] = MakeTestClient(session_mgr);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "forward", "first-object" }), { 1 } };

    auto subscribe_handler = TestForwardingSubscribeHandler::Create(ftn, 3);
    subscriber->SubscribeTrack(subscribe_handler);
    REQUIRE(
      WaitFor([&subscribe_handler] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 10'000, { 0, 0 });
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler] { return publish_handler->CanPublish(); }));

    // Framing that leaves the subgroup ID out of the header, to be taken from the first object.
    constexpr std::uint64_t first_object_id = 7;
    const std::vector<std::uint8_t> payload(8, 0x2b);
    const ObjectHeaders headers{ .group_id = 0,
                                 .object_id = first_object_id,
                                 .subgroup_id = first_object_id,
                                 .payload_length = payload.size(),
                                 .status = ObjectStatus::kAvailable,
                                 .priority = 3,
                                 .ttl = 10'000,
                                 .track_mode = TrackMode::kStream };
    std::optional<messages::StreamHeaderProperties> stream_mode;
    stream_mode.emplace(true, messages::SubgroupIdType::kSetFromFirstObject, false, false, true);
    REQUIRE_EQ(publish_handler->PublishObject(headers, payload, stream_mode),
               PublishTrackHandler::PublishObjectStatus::kOk);

    // The header cannot say which subgroup this is, so it is read from the object that follows.
    REQUIRE(WaitFor([&subscribe_handler] { return subscribe_handler->GetSubgroupCount() == 1; }));

    const auto subgroups = subscribe_handler->GetSubgroups();
    REQUIRE_EQ(subgroups.size(), 1);
    CHECK_EQ(subgroups.front().subgroup_id, first_object_id);
    CHECK_EQ(subgroups.front().properties.subgroup_id_mode, messages::SubgroupIdType::kSetFromFirstObject);

    // That object is left where it is, so it is passed on along with the rest.
    CHECK(WaitFor([&subscribe_handler] {
        const auto current = subscribe_handler->GetSubgroups();
        return !current.empty() && DecodeForwardedObjects(current.front()).size() == 1;
    }));
    CHECK_EQ(DecodeForwardedObjects(subscribe_handler->GetSubgroups().front()).front(), payload);
}

TEST_CASE("Integration - Invalid stream type is a PROTOCOL_VIOLATION")
{
    auto session_mgr = MakeTestSessionManager();

    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);
    auto [subscriber, _] = MakeTestClient(session_mgr);
    auto [publisher, __] = MakeTestClient(session_mgr);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "invalid", "stream-type" }), { 1 } };

    auto subscribe_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
    subscriber->SubscribeTrack(subscribe_handler);
    REQUIRE(
      WaitFor([&subscribe_handler] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 10'000, { 0, 0 });
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler] { return publish_handler->CanPublish(); }));

    const auto connection = subscriber->GetDefaultConnection();
    const auto pq_connection = std::dynamic_pointer_cast<PicoQuicConnection>(connection);
    REQUIRE(pq_connection != nullptr);

    constexpr std::uint64_t peer_unidirectional_stream_id = 203;
    const auto stream = pq_connection->AddStream(peer_unidirectional_stream_id, nullptr);
    REQUIRE(stream != nullptr);
    REQUIRE_FALSE(stream->IsBidirectional());

    const std::vector<std::uint8_t> no_such_type{ 0x00, 0x00 };
    {
        std::lock_guard _(stream->rx_mutex);
        stream->rx_data.Push(std::span<const std::uint8_t>{ no_such_type });
    }

    // Should be rejected and the originating (subscriber's in this case) connection closed.
    CHECK_FALSE(connection->OnRecvStream(stream));
    CHECK_EQ(connection->metrics.rx_stream_invalid_type, 1);
    CHECK(WaitFor([&connection] { return connection->GetStatus() == Connection::Status::kRemoteRequestClose; }));

    // Any other (publisher's in this case) session should stay up.
    CHECK_EQ(publisher->GetDefaultConnection()->GetStatus(), Connection::Status::kReady);

    // Which leaves the track with nothing to arrive on, the subscription having gone with it.
    const std::vector<std::uint8_t> payload(8, 0x5c);
    const ObjectHeaders headers{ .group_id = 0,
                                 .object_id = 0,
                                 .subgroup_id = 0,
                                 .payload_length = payload.size(),
                                 .status = ObjectStatus::kAvailable,
                                 .priority = 3,
                                 .ttl = 10'000,
                                 .track_mode = TrackMode::kStream };
    publish_handler->PublishObject(headers, payload);
    CHECK_FALSE(WaitFor([&subscribe_handler] { return subscribe_handler->GetReceivedCount() >= 1; }, kNegativeTimeout));
}

TEST_CASE("Integration - Failed publish does not create subgroup state")
{
    auto session_mgr = MakeTestSessionManager();

    // Setup a subscriber and publisher.
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);
    auto [subscriber, _] = MakeTestClient(session_mgr);
    auto [publisher, __] = MakeTestClient(session_mgr);
    FullTrackName ftn;
    ftn.name_space = TrackNamespace(std::vector<std::string>{ "test", "paused_publish" });
    ftn.name = { 0x01 };

    auto sub_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
    subscriber->SubscribeTrack(sub_handler);
    REQUIRE(WaitFor([&sub_handler]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    auto pub_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 1000, { 0, 0 });
    publisher->PublishTrack(pub_handler);
    REQUIRE(WaitFor([&pub_handler]() { return pub_handler->CanPublish(); }));

    // Pause the publisher.
    pub_handler->SetStatus(PublishTrackHandler::Status::kPaused);

    // Publish a subgroup-opening object against paused handler.
    constexpr uint64_t group_id = 0;
    constexpr uint64_t subgroup_id = 0;
    const std::vector<uint8_t> payload{ 0x01 };
    const ObjectHeaders headers{ .group_id = group_id,
                                 .object_id = 0,
                                 .subgroup_id = subgroup_id,
                                 .payload_length = payload.size(),
                                 .status = ObjectStatus::kAvailable,
                                 .priority = 128,
                                 .ttl = 1000,
                                 .track_mode = TrackMode::kStream };
    REQUIRE_EQ(pub_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kPaused);

    // Unpause.
    pub_handler->SetStatus(PublishTrackHandler::Status::kOk);

    // If the caller attempts to publish the next object in the subgroup as though the first passed, we should
    // succeed on this next object, having now created stream state.
    SUBCASE("PublishObject")
    {
        const ObjectHeaders next_header = { .group_id = group_id,
                                            .object_id = 1,
                                            .subgroup_id = subgroup_id,
                                            .payload_length = payload.size(),
                                            .status = ObjectStatus::kAvailable,
                                            .priority = 128,
                                            .ttl = 1000,
                                            .track_mode = TrackMode::kStream };
        const auto status = pub_handler->PublishObject(next_header, payload);
        REQUIRE_EQ(status, PublishTrackHandler::PublishObjectStatus::kOk);
        REQUIRE(WaitFor([&sub_handler]() { return sub_handler->GetReceivedCount() == 1; }));

        const auto received_objects = sub_handler->GetReceivedObjects();
        REQUIRE_EQ(received_objects.size(), 1);
        const auto recv = received_objects.front();
        CHECK_EQ(recv.group_id, group_id);
        CHECK_EQ(recv.subgroup_id, subgroup_id);
        CHECK_EQ(recv.object_id, next_header.object_id);
        CHECK_EQ(recv.status, next_header.status);
        CHECK_EQ(recv.data, payload);
    }

    // If the caller attempts to forward the next object in the subgroup as though the first passed, we should fail
    // due to no stream state setup.
    SUBCASE("ForwardPublishedData")
    {
        messages::StreamSubGroupObject next_object;
        next_object.object_delta = 0;
        next_object.object_status = ObjectStatus::kAvailable;
        next_object.payload = payload;
        const auto stream_mode = pub_handler->GetStreamMode();
        next_object.properties.emplace(stream_mode.value());
        Bytes encoded_object;
        encoded_object << next_object;
        const auto status = pub_handler->ForwardPublishedData(
          false, group_id, subgroup_id, std::make_shared<const std::vector<uint8_t>>(std::move(encoded_object)));
        CHECK_EQ(status, PublishTrackHandler::PublishObjectStatus::kInternalError);
    }
}

TEST_CASE("Integration - New subgroup preserves object IDs")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);

    auto test_subgroup_roll = [&](const std::string& protocol_scheme) {
        auto [subscriber_session, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [publisher_session, __] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        FullTrackName ftn;
        ftn.name_space = TrackNamespace(std::vector<std::string>{ "test", "subgroup_roll" });
        ftn.name = { 0x01 };

        // Publisher.
        auto pub_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 1000, { 0, 0 });
        publisher_session->PublishTrack(pub_handler);
        const bool pub_ready = WaitFor([&pub_handler]() { return pub_handler->CanPublish(); });
        REQUIRE(pub_ready);

        // Subscriber.
        auto sub_handler = TestSubscribeHandler::Create(ftn, 3, std::nullopt);
        std::promise<void> all_received_promise;
        auto all_received_future = all_received_promise.get_future();
        constexpr std::size_t total_objects = 7;
        sub_handler->SetObjectCountPromise(total_objects, std::move(all_received_promise));
        subscriber_session->SubscribeTrack(sub_handler);
        const bool sub_ready =
          WaitFor([&sub_handler]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; });
        REQUIRE(sub_ready);

        // Publishes objects with headers in payload.
        auto publish_object = [&](uint64_t group_id,
                                  uint64_t subgroup_id,
                                  uint64_t object_id,
                                  std::optional<bool> first_object = true,
                                  std::optional<messages::SubgroupIdType> subgroup_id_mode = std::nullopt) {
            std::vector payload = { static_cast<uint8_t>(group_id),
                                    static_cast<uint8_t>(subgroup_id),
                                    static_cast<uint8_t>(object_id) };
            ObjectHeaders headers = { .group_id = group_id,
                                      .object_id = object_id,
                                      .subgroup_id = subgroup_id,
                                      .payload_length = payload.size(),
                                      .status = ObjectStatus::kAvailable,
                                      .priority = 3,
                                      .ttl = 1000,
                                      .track_mode = TrackMode::kStream,
                                      .extensions = std::nullopt,
                                      .immutable_extensions = std::nullopt };
            std::optional<messages::StreamHeaderProperties> stream_mode;
            if (first_object.has_value()) {
                stream_mode.emplace(
                  true, subgroup_id_mode.value_or(messages::SubgroupIdType::kExplicit), false, false, *first_object);
            }
            auto status = pub_handler->PublishObject(headers, payload, stream_mode);
            REQUIRE_EQ(status, PublishTrackHandler::PublishObjectStatus::kOk);
        };

        // Subgroup 0.
        publish_object(0, 0, 0);
        publish_object(0, 0, 1, std::nullopt);
        pub_handler->EndSubgroup(0, 0, true);
        // Subgroup 1.
        publish_object(0, 1, 2);
        pub_handler->EndSubgroup(0, 1, true);
        // Subgroup 2, replicating a relay mid-subgroup forward (non-original first object).
        publish_object(0, 2, 3, false);
        publish_object(0, 2, 4, std::nullopt);
        // Subgroup 5, deriving its subgroup ID from its first object ID.
        publish_object(0, 5, 5, true, messages::SubgroupIdType::kSetFromFirstObject);
        // Let's end on a new group.
        publish_object(1, 0, 0);

        // Make sure we got everything.
        auto receive_status = all_received_future.wait_for(std::chrono::milliseconds(3000));
        REQUIRE(receive_status == std::future_status::ready);
        const auto received = sub_handler->GetReceivedObjects();
        REQUIRE_EQ(received.size(), total_objects);

        // Headers should match payloads.
        for (const auto& obj : received) {
            CHECK_EQ(obj.group_id, obj.data[0]);
            CHECK_EQ(obj.subgroup_id, obj.data[1]);
            CHECK_EQ(obj.object_id, obj.data[2]);
            // Validate original first object roundtrip. The subgroup header is only set on
            // first object of the subgroup stream (which may or may not be the subgroup's original first object).
            const bool is_first_subgroup_object = (obj.group_id == 0 && obj.subgroup_id == 0 && obj.object_id == 0) ||
                                                  (obj.group_id == 0 && obj.subgroup_id == 1 && obj.object_id == 2) ||
                                                  (obj.group_id == 0 && obj.subgroup_id == 2 && obj.object_id == 3) ||
                                                  (obj.group_id == 0 && obj.subgroup_id == 5 && obj.object_id == 5) ||
                                                  (obj.group_id == 1 && obj.subgroup_id == 0 && obj.object_id == 0);
            CHECK_EQ(obj.stream_mode.has_value(), is_first_subgroup_object);
            if (obj.stream_mode.has_value()) {
                const bool expected_original_first = obj.group_id != 0 || obj.subgroup_id != 2;
                CHECK_EQ(obj.stream_mode->first_object, expected_original_first);
            }
        }
    };

    SUBCASE("Raw QUIC")
    {
        CAPTURE("Raw QUIC");
        test_subgroup_roll("moq");
    }

    SUBCASE("WebTransport")
    {
        CAPTURE("WebTransport");
        test_subgroup_roll("https");
    }
}

TEST_CASE("Integration - Dynamic groups support roundtrip")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 4);

    auto test_dynamic_groups = [&](const std::string& protocol_scheme, bool dynamic_groups) {
        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [subscriber, __] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        FullTrackName ftn;
        ftn.name_space = TrackNamespace({ "namespace" });
        ftn.name = { 1, 2, 3 };

        // Publish the track, watching for a new group request.
        auto new_group_was_requested = std::make_shared<std::atomic_bool>(false);
        const auto pub_handler = std::make_shared<CallbackPublishTrackHandler>(
          ftn,
          1,
          5000,
          [new_group_was_requested](const PublishTrackHandler::Status status) {
              // Ensure we get the status callback.
              if (status == PublishTrackHandler::Status::kNewGroupRequested) {
                  new_group_was_requested->store(true);
              }
          },
          dynamic_groups);
        publisher->PublishTrack(pub_handler);
        const bool pub_ready = WaitFor([&pub_handler]() { return pub_handler->CanPublish(); });
        REQUIRE(pub_ready);

        // Subscribe to the track and wait for setup.
        const auto sub_handler = SubscribeTrackHandler::Create(ftn, 0, std::nullopt);
        CHECK_NOTHROW(subscriber->SubscribeTrack(sub_handler));
        const bool sub_ready =
          WaitFor([&sub_handler]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; });
        REQUIRE(sub_ready);

        // The subscriber's handler should reflect the publisher's declared dynamic group support.
        CHECK_EQ(sub_handler->IsNewGroupRequestSupported(), dynamic_groups);

        // If there is support, check a request will make it back to the publisher.
        if (dynamic_groups) {
            REQUIRE(sub_handler->RequestNewGroup());
            const bool received = WaitFor([new_group_was_requested]() { return new_group_was_requested->load(); });
            CHECK(received);
        }
    };

    auto test_dynamic_groups_publisher_initiated = [&](const std::string& protocol_scheme) {
        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [subscriber, sub_callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        TrackNamespace prefix_namespace({ "dyngrp" });

        FullTrackName ftn;
        ftn.name_space = prefix_namespace;
        ftn.name = { 1, 2, 3 };

        // Subscriber sets up SubscribeNamespace first, then publisher publishes.
        std::promise<FullTrackName> publish_promise;
        auto publish_future = publish_promise.get_future();
        sub_callbacks->SetPublishReceivedPromise(std::move(publish_promise));

        auto ns_handler = SubscribeNamespaceHandler::Create(prefix_namespace, SubscribeNamespaceHandler::Mode::kTracks);
        CHECK_NOTHROW(subscriber->SubscribeNamespace(ns_handler));

        // Wait for the namespace subscription to settle before publishing.
        const bool ns_ok =
          WaitFor([&ns_handler]() { return ns_handler->GetStatus() == SubscribeNamespaceHandler::Status::kOk; });
        REQUIRE(ns_ok);

        // Publish the track, watching for a new group request.
        auto new_group_was_requested = std::make_shared<std::atomic_bool>(false);
        const auto pub_handler = std::make_shared<CallbackPublishTrackHandler>(
          ftn, 1, 5000, [new_group_was_requested](const PublishTrackHandler::Status status) {
              if (status == PublishTrackHandler::Status::kNewGroupRequested) {
                  new_group_was_requested->store(true);
              }
          });
        publisher->PublishTrack(pub_handler);
        const bool pub_ready = WaitFor([&pub_handler]() { return pub_handler->CanPublish(); });
        REQUIRE(pub_ready);

        // Subscriber should receive the PUBLISH for this track via namespace match.
        auto publish_status = publish_future.wait_for(std::chrono::milliseconds(3000));
        REQUIRE(publish_status == std::future_status::ready);
        const auto& received_name = publish_future.get();
        CHECK_EQ(received_name.name_space, ftn.name_space);
        CHECK_EQ(received_name.name, ftn.name);

        // Get the subscribe handler created by PublishReceived.
        auto sub_handler = sub_callbacks->GetLastPublishReceivedSubHandler();
        REQUIRE(sub_handler);

        // Wait for the subscribe to be set up.
        const bool sub_ready =
          WaitFor([&sub_handler]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; });
        REQUIRE(sub_ready);

        // Should reflect dynamic group support from the publisher.
        CHECK(sub_handler->IsNewGroupRequestSupported());

        // Request a new group; it should make it back to the publisher.
        REQUIRE(sub_handler->RequestNewGroup());
        const bool received = WaitFor([new_group_was_requested]() { return new_group_was_requested->load(); });
        CHECK(received);
    };

    SUBCASE("Raw QUIC")
    {
        test_dynamic_groups("moq", true);
    }

    SUBCASE("WebTransport")
    {
        test_dynamic_groups("https", true);
    }

    SUBCASE("Raw QUIC - Publisher initiated")
    {
        test_dynamic_groups_publisher_initiated("moq");
    }

    SUBCASE("WebTransport - Publisher initiated")
    {
        test_dynamic_groups_publisher_initiated("https");
    }
}

TEST_CASE("Integration - Dedicated bidirectional request streams")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 4);

    auto test_dedicated_request_streams = [&](const std::string& protocol_scheme) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        TrackNamespace prefix(std::vector<std::string>{ "ctrl", "stream" });

        std::promise<TestServer::SubscribeNamespaceDetails> ns_server_promise;
        std::future<TestServer::SubscribeNamespaceDetails> ns_server_future = ns_server_promise.get_future();
        server->SetSubscribeNamespacePromise(std::move(ns_server_promise));

        auto ns_handler = SubscribeNamespaceHandler::Create(prefix, SubscribeNamespaceHandler::Mode::kTracks);
        CHECK_NOTHROW(session->SubscribeNamespace(ns_handler));

        REQUIRE(ns_server_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        CHECK(ns_server_future.get().prefix_namespace == prefix);

        const bool ns_ready =
          WaitFor([&ns_handler]() { return ns_handler->GetStatus() == SubscribeNamespaceHandler::Status::kOk; });
        REQUIRE(ns_ready);

        // Each request carries its control messages on a bidirectional stream of its own.
        const auto ns_stream_ids = GetOpenRequestStreamIds(session);
        REQUIRE(ns_stream_ids.size() == 1);

        FullTrackName ftn;
        ftn.name_space = prefix;
        ftn.name = { 1, 2, 3 };

        const auto sub_handler = SubscribeTrackHandler::Create(ftn, 0, std::nullopt);
        CHECK_NOTHROW(session->SubscribeTrack(sub_handler));

        const bool sub_ready =
          WaitFor([&sub_handler]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; });
        REQUIRE(sub_ready);
        const auto sub_stream_ids = GetOpenRequestStreamIds(session);
        CHECK(sub_stream_ids.size() == ns_stream_ids.size() + 1);

        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto pub_handler = std::make_shared<CallbackPublishTrackHandler>(ftn, 1, 5000, [](const auto&) {});
        CHECK_NOTHROW(publisher->PublishTrack(pub_handler));
        const bool pub_ready = WaitFor([&pub_handler]() { return pub_handler->CanPublish(); });
        REQUIRE(pub_ready);
        const auto pub_stream_ids = GetOpenRequestStreamIds(publisher);
        REQUIRE(pub_stream_ids.size() == 1);

        TrackNamespace pub_ns(std::vector<std::string>{ "ctrl", "publish" });
        std::promise<TestServer::PublishNamespaceDetails> pub_ns_server_promise;
        std::future<TestServer::PublishNamespaceDetails> pub_ns_server_future = pub_ns_server_promise.get_future();
        server->SetPublishNamespacePromise(std::move(pub_ns_server_promise));

        const auto pub_ns_handler = TestPublishNamespaceHandler::Create(pub_ns);
        CHECK_NOTHROW(publisher->PublishNamespace(pub_ns_handler));
        REQUIRE(pub_ns_server_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        (void)pub_ns_server_future.get();

        const bool pub_ns_ready =
          WaitFor([&pub_ns_handler]() { return pub_ns_handler->GetStatus() == PublishNamespaceHandler::Status::kOk; });
        REQUIRE(pub_ns_ready);
        // Each request gets its own request stream, even on the same connection.
        CHECK(GetOpenRequestStreamIds(publisher).size() == pub_stream_ids.size() + 1);
    };

    SUBCASE("Raw QUIC")
    {
        test_dedicated_request_streams("moq");
    }

    SUBCASE("WebTransport")
    {
        test_dedicated_request_streams("https");
    }
}

TEST_CASE("Integration - Unbound publish track cannot create streams")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);

    auto test_unbound_publish = [&](const std::string& protocol_scheme) {
        auto [subscriber, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        FullTrackName ftn;
        ftn.name_space = TrackNamespace(std::vector<std::string>{ "unbind", "publish" });
        ftn.name = { 7, 8, 9 };
        const auto track_alias = TrackHash(ftn).track_fullname_hash;

        std::promise<TestServer::SubscribeDetails> subscribe_promise;
        std::future<TestServer::SubscribeDetails> subscribe_future = subscribe_promise.get_future();
        server->SetSubscribePromise(std::move(subscribe_promise));

        const auto sub_handler = TestForwardingSubscribeHandler::Create(ftn, 0);
        CHECK_NOTHROW(subscriber->SubscribeTrack(sub_handler));
        REQUIRE(subscribe_future.wait_for(kDefaultTimeout) == std::future_status::ready);
        (void)subscribe_future.get();
        REQUIRE(WaitFor([&] { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        // The server binds a publish track handler to serve this subscriber.
        const auto pub_handler = server->GetSubscriberPublishHandler(track_alias);
        REQUIRE(pub_handler != nullptr);
        REQUIRE(WaitFor([&pub_handler]() { return pub_handler->CanPublish(); }));

        const std::vector<std::uint8_t> payload(64, 0x5a);
        const auto header_for = [&payload](const std::uint64_t group_id) {
            return ObjectHeaders{ .group_id = group_id,
                                  .object_id = 0,
                                  .subgroup_id = 0,
                                  .payload_length = payload.size(),
                                  .status = ObjectStatus::kAvailable,
                                  .priority = 3,
                                  .ttl = 5000,
                                  .track_mode = TrackMode::kStream };
        };

        // Baseline: a new group opens a stream while the track is still bound.
        REQUIRE_EQ(pub_handler->PublishObject(header_for(0), payload), PublishTrackHandler::PublishObjectStatus::kOk);
        REQUIRE(WaitFor([&] { return sub_handler->GetSubgroupCount() == 1; }));

        REQUIRE(server->UnbindSubscriberPublishTrack(track_alias));
        REQUIRE(WaitFor([&] { return sub_handler->GetSubgroups().front().ended; }));
        CHECK(sub_handler->GetSubgroups().front().reset);

        /*
         * Once unbound, the handler must refuse every publish rather than opening a stream on a
         * connection it is no longer attached to. Each attempt uses a fresh group so that a stream
         * would have to be created if the refusal did not hold.
         */
        std::uint64_t group_id = 1;
        for (int attempt = 0; attempt < 5; ++attempt) {
            CHECK_EQ(pub_handler->PublishObject(header_for(group_id++), payload),
                     PublishTrackHandler::PublishObjectStatus::kNoSubscribers);
        }
    };

    SUBCASE("Raw QUIC")
    {
        test_unbound_publish("moq");
    }

    SUBCASE("WebTransport")
    {
        test_unbound_publish("https");
    }
}

TEST_CASE("Integration - PUBLISH_DONE Stream Count")
{
    auto session_mgr = MakeTestSessionManager();
    // Every scenario below connects its own clients.
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 32);

    const std::vector<std::uint8_t> payload(64, 0x5a);
    const ObjectHeaders headers{ .group_id = 0,
                                 .object_id = 0,
                                 .subgroup_id = 0,
                                 .payload_length = payload.size(),
                                 .status = ObjectStatus::kAvailable,
                                 .priority = 3,
                                 .ttl = 5000,
                                 .track_mode = TrackMode::kStream };

    // One subgroup stream per group.
    const auto publish_groups = [&](const std::shared_ptr<PublishTrackHandler>& pub_handler,
                                    const std::uint64_t nb_groups) {
        for (std::uint64_t group_id = 0; group_id < nb_groups; group_id++) {
            ObjectHeaders group_headers = headers;
            group_headers.group_id = group_id;
            REQUIRE_EQ(pub_handler->PublishObject(group_headers, payload),
                       PublishTrackHandler::PublishObjectStatus::kOk);
        }
    };

    std::uint8_t next_track = 0;
    const auto make_track = [&next_track](const std::string& path) {
        return FullTrackName{ TrackNamespace(std::vector<std::string>{ "publish-done", path }), { next_track++ } };
    };

    // The server unbinds the handler it bound for a subscribing client.
    const auto server_ends = [&](const std::string& protocol_scheme, const std::uint64_t nb_streams) {
        CAPTURE(nb_streams);
        const auto subscriber_client = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto& subscriber = subscriber_client.first;
        const auto ftn = make_track("server");
        const auto track_alias = TrackHash(ftn).track_fullname_hash;

        const auto sub_handler = SubscribeTrackHandler::Create(ftn, 0, std::nullopt);
        subscriber->SubscribeTrack(sub_handler);

        std::shared_ptr<TestPublishTrackHandler> pub_handler;
        REQUIRE(WaitFor([&] {
            pub_handler = server->GetSubscriberPublishHandler(track_alias);
            return pub_handler != nullptr && pub_handler->CanPublish();
        }));
        publish_groups(pub_handler, nb_streams);

        REQUIRE(server->UnbindSubscriberPublishTrack(track_alias, true));

        REQUIRE(WaitFor([&sub_handler] { return sub_handler->GetPublishDoneStreamCount().has_value(); }));
        CHECK_EQ(*sub_handler->GetPublishDoneStreamCount(), nb_streams);
        CHECK(WaitFor([&subscriber] { return GetOpenRequestStreamIds(subscriber).empty(); }));
    };

    // The server only forwards a client's PUBLISH once someone subscribes to the track.
    const auto subscribe_first = [&](const std::string& protocol_scheme, const FullTrackName& ftn) {
        auto [subscriber, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        const auto sub_handler = SubscribeTrackHandler::Create(ftn, 0, std::nullopt);
        subscriber->SubscribeTrack(sub_handler);
        REQUIRE(WaitFor([&sub_handler] { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));
        return std::make_pair(subscriber, sub_handler);
    };

    // A publishing client unpublishes its track, which the server receives through PUBLISH.
    const auto client_ends = [&](const std::string& protocol_scheme, const std::uint64_t nb_streams) {
        CAPTURE(nb_streams);
        const auto ftn = make_track("client");
        const auto track_alias = TrackHash(ftn).track_fullname_hash;
        const auto subscription = subscribe_first(protocol_scheme, ftn);
        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        const auto pub_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 5000, { 0, 0 });
        publisher->PublishTrack(pub_handler);
        REQUIRE(WaitFor([&pub_handler] { return pub_handler->CanPublish(); }));

        const auto sub_handler = server->GetPublisherSubscribeHandler(track_alias);
        REQUIRE(sub_handler != nullptr);
        publish_groups(pub_handler, nb_streams);

        publisher->UnpublishTrack(pub_handler);

        REQUIRE(WaitFor([&sub_handler] { return sub_handler->GetPublishDoneStreamCount().has_value(); }));
        CHECK_EQ(*sub_handler->GetPublishDoneStreamCount(), nb_streams);
    };

    const auto run_all = [&](const std::string& protocol_scheme) {
        for (const std::uint64_t nb_streams : { 0, 1, 3 }) {
            server_ends(protocol_scheme, nb_streams);
            client_ends(protocol_scheme, nb_streams);
        }
    };

    SUBCASE("Raw QUIC")
    {
        run_all("moq");
    }

    SUBCASE("WebTransport")
    {
        run_all("https");
    }
}

TEST_CASE("Integration - New group requests preserve server forwarding state")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);
    std::string scheme = "moq";
    SUBCASE("Raw QUIC") {}
    SUBCASE("WebTransport")
    {
        scheme = "https";
    }

    auto [subscriber, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, scheme);
    const FullTrackName ftn{ TrackNamespace({ "paused-new-group" }), { 1 } };
    const auto sub_handler = TestSubscribeHandler::Create(ftn, 0, std::nullopt);
    subscriber->SubscribeTrack(sub_handler);
    REQUIRE(WaitFor([&]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));
    const auto pub_handler = server->GetSubscriberPublishHandler(TrackHash(ftn).track_fullname_hash);
    REQUIRE(pub_handler);
    const auto session = pub_handler->GetSession().lock();
    REQUIRE(session);
    const auto connection = std::dynamic_pointer_cast<PicoQuicConnection>(session->GetDefaultConnection());
    REQUIRE(connection);
    const auto request_stream_ids = GetOpenRequestStreamIds(session);
    REQUIRE(request_stream_ids.size() == 1);
    const auto stream = connection->GetStream(*request_stream_ids.begin());
    REQUIRE(stream);

    for (const auto forward :
         { std::optional<std::uint8_t>{}, std::optional<std::uint8_t>{ 0 }, std::optional<std::uint8_t>{ 1 } }) {
        const auto acknowledgements = sub_handler->RequestUpdateOks();
        REQUIRE(sub_handler->Pause());
        REQUIRE(WaitFor([&]() { return sub_handler->RequestUpdateOks() == acknowledgements + 1; }));
        REQUIRE(WaitFor([&]() { return pub_handler->GetStatus() == PublishTrackHandler::Status::kPaused; }));

        // Inject the wire update because RequestNewGroup always sends FORWARD=1.
        const auto params = messages::Parameters{}
                              .Add(messages::ParameterType::kNewGroupRequest, std::uint64_t{ 0 })
                              .AddOptional(messages::ParameterType::kForward, forward);
        auto msg = messages::Message{}.PrependType(messages::ControlMessageType::kRequestUpdate).ReserveLength();
        msg.Append(UintVar{ 100 });
        msg.Append(params);
        const auto bytes = msg.ToBytes();
        {
            std::lock_guard lock(stream->rx_mutex);
            stream->rx_data.Push(*bytes);
        }
        connection->OnRecvStream(stream);

        REQUIRE(WaitFor([&]() { return sub_handler->RequestUpdateOks() == acknowledgements + 2; }));
        const bool resumed = forward == 1;
        CHECK_EQ(pub_handler->GetStatus(),
                 resumed ? PublishTrackHandler::Status::kNewGroupRequested : PublishTrackHandler::Status::kPaused);
        const Bytes payload{ 42 };
        const ObjectHeaders headers{ .group_id = 1,
                                     .object_id = 0,
                                     .subgroup_id = 0,
                                     .payload_length = payload.size(),
                                     .status = ObjectStatus::kAvailable };
        CHECK_EQ(pub_handler->PublishObject(headers, payload),
                 resumed ? PublishTrackHandler::PublishObjectStatus::kOk
                         : PublishTrackHandler::PublishObjectStatus::kPaused);
        REQUIRE(sub_handler->Resume());
        REQUIRE(WaitFor([&]() { return sub_handler->RequestUpdateOks() == acknowledgements + 3; }));
    }
}

TEST_CASE("Integration - Request updates reuse the handler's request stream")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, false, std::nullopt, 4);

    auto test_request_update_stream = [&](const std::string& protocol_scheme) {
        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);
        auto [subscriber, __] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        FullTrackName ftn;
        ftn.name_space = TrackNamespace(std::vector<std::string>{ "ctrl", "update" });
        ftn.name = { 4, 5, 6 };

        auto new_group_was_requested = std::make_shared<std::atomic_bool>(false);
        const auto pub_handler = std::make_shared<CallbackPublishTrackHandler>(
          ftn, 1, 5000, [new_group_was_requested](const PublishTrackHandler::Status status) {
              if (status == PublishTrackHandler::Status::kNewGroupRequested) {
                  new_group_was_requested->store(true);
              }
          });
        CHECK_NOTHROW(publisher->PublishTrack(pub_handler));
        const bool pub_ready = WaitFor([&pub_handler]() { return pub_handler->CanPublish(); });
        REQUIRE(pub_ready);

        const auto sub_handler = SubscribeTrackHandler::Create(ftn, 0, std::nullopt);
        CHECK_NOTHROW(subscriber->SubscribeTrack(sub_handler));

        const bool sub_ready =
          WaitFor([&sub_handler]() { return sub_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; });
        REQUIRE(sub_ready);

        // The update must go out on the handler's existing request stream rather than opening a new
        // one.
        const auto streams_before = GetOpenRequestStreamIds(subscriber);
        REQUIRE(streams_before.size() == 1);

        REQUIRE(sub_handler->RequestNewGroup());

        const bool received = WaitFor([new_group_was_requested]() { return new_group_was_requested->load(); });
        CHECK(received);
        CHECK(GetOpenRequestStreamIds(subscriber) == streams_before);
    };

    SUBCASE("Raw QUIC")
    {
        test_request_update_stream("moq");
    }

    SUBCASE("WebTransport")
    {
        test_request_update_stream("https");
    }
}

TEST_CASE("Integration - Stream data is delivered before its FIN callback")
{
    constexpr std::size_t object_count = 150;
    auto session_mgr = MakeTestSessionManager();

    auto server = MakeTestServer(session_mgr, false, std::nullopt, 2);
    auto [subscriber, _] = MakeTestClient(session_mgr, true, std::nullopt, "moq", 50);
    auto [publisher, __] = MakeTestClient(session_mgr);

    const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "stream", "close-ordering" }), { 1 } };

    auto subscribe_handler = CloseOrderingSubscribeHandler::Create(ftn);
    subscriber->SubscribeTrack(subscribe_handler);
    REQUIRE(
      WaitFor([&subscribe_handler] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

    auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 10'000, { 0, 0 });
    publisher->PublishTrack(publish_handler);
    REQUIRE(WaitFor([&publish_handler] { return publish_handler->CanPublish(); }));

    const std::vector<std::uint8_t> payload(4096, 0xa5);
    for (std::size_t object_id = 0; object_id < object_count; ++object_id) {
        const ObjectHeaders headers{ .group_id = 0,
                                     .object_id = object_id,
                                     .subgroup_id = 0,
                                     .payload_length = payload.size(),
                                     .status = ObjectStatus::kAvailable,
                                     .priority = 3,
                                     .ttl = 10'000,
                                     .track_mode = TrackMode::kStream };
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
    }
    publish_handler->EndSubgroup(0, 0, true);

    REQUIRE(WaitFor([&subscribe_handler] {
        return subscribe_handler->GetReceivedCountAtClose() != CloseOrderingSubscribeHandler::kNotClosed;
    }));
    CHECK_EQ(subscribe_handler->GetReceivedCountAtClose(), object_count);
}

TEST_CASE("Integration - Subscription subgroup close")
{
    const auto test_subgroup_release = [](const std::string& protocol_scheme) {
        auto session_mgr = MakeTestSessionManager();

        auto server = MakeTestServer(session_mgr, true, std::nullopt, 2);
        auto [subscriber, callbacks] =
          MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme, kStreamSweepDisabledMs);
        auto [publisher, _] = MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme);

        const FullTrackName ftn{ TrackNamespace(std::vector<std::string>{ "stream", "release" }), { 1 } };

        auto subscribe_handler = SubscribeTrackHandler::Create(ftn, 0, std::nullopt);
        subscriber->SubscribeTrack(subscribe_handler);
        REQUIRE(WaitFor(
          [&subscribe_handler] { return subscribe_handler->GetStatus() == SubscribeTrackHandler::Status::kOk; }));

        auto publish_handler = PublishTrackHandler::Create(ftn, TrackMode::kStream, 3, 3, 10'000, { 0, 0 });
        publisher->PublishTrack(publish_handler);
        REQUIRE(WaitFor([&publish_handler] { return publish_handler->CanPublish(); }));

        const std::vector<std::uint8_t> payload(16, 0xa5);
        const ObjectHeaders headers{ .group_id = 0,
                                     .object_id = 0,
                                     .subgroup_id = 0,
                                     .payload_length = payload.size(),
                                     .status = ObjectStatus::kAvailable,
                                     .priority = 3,
                                     .ttl = 10'000,
                                     .track_mode = TrackMode::kStream };
        REQUIRE_EQ(publish_handler->PublishObject(headers, payload), PublishTrackHandler::PublishObjectStatus::kOk);
        publish_handler->EndSubgroup(0, 0, true);

        REQUIRE(WaitFor([callbacks = callbacks] { return !callbacks->GetClosedStreamIds().empty(); }));
        const auto closed_stream_ids = callbacks->GetClosedStreamIds();
        REQUIRE_EQ(closed_stream_ids.size(), 1);
        const auto stream_id = closed_stream_ids.front();
        CHECK(callbacks->CheckStreamState(stream_id)->contains(StreamClosedFlag::kFin));
        const auto connection = std::static_pointer_cast<PicoQuicConnection>(subscriber->GetDefaultConnection());
        CHECK(WaitFor([&] { return connection->GetStream(stream_id) == nullptr; }));
        CHECK_EQ(subscribe_handler->GetStatus(), SubscribeTrackHandler::Status::kOk);
    };

    SUBCASE("Raw QUIC")
    {
        test_subgroup_release("moq");
    }
    SUBCASE("WebTransport")
    {
        test_subgroup_release("https");
    }
    SUBCASE("QMUX")
    {
        test_subgroup_release("qmux");
    }
}

namespace quicr {
    static bool operator==(const messages::TrackExtensions& lhs, const messages::TrackExtensions& rhs)
    {
        auto lhs_map = lhs.extensions.Pairs();
        auto rhs_map = rhs.extensions.Pairs();
        constexpr auto immutable_key = static_cast<std::uint64_t>(messages::ExtensionType::kImmutable);
        lhs_map.erase(immutable_key);
        rhs_map.erase(immutable_key);
        return lhs_map == rhs_map && lhs.immutable_extensions.Pairs() == rhs.immutable_extensions.Pairs();
    }

    static bool operator==(const TrackStatusResponse& lhs, const TrackStatusResponse& rhs)
    {
        return lhs.largest_location == rhs.largest_location && lhs.track_properties == rhs.track_properties;
    }

}

TEST_CASE("Integration - Track Status")
{
    SessionManager session_mgr = MakeTestSessionManager();
    const auto server = MakeTestServer(session_mgr, false, std::nullopt, 4);

    auto test_track_status = [&](const std::string& protocol_scheme) {
        auto [subscriber, subscriber_client] =
          MakeTestClient(session_mgr, true, std::nullopt, protocol_scheme, kStreamSweepDisabledMs);
        const FullTrackName track{ TrackNamespace(std::vector<std::string>{ "ctrl", "update" }), { 4, 5, 6 } };
        const TrackStatusResponse expected{
            .largest_location = messages::Location{ 1, 2 },
            .track_properties =
              messages::TrackExtensions{}
                .Add(messages::ExtensionType::kDynamicGroups, true)
                .AddImmutable(messages::ExtensionType::kDefaultPublisherGroupOrder, messages::GroupOrder::kAscending),
        };
        server->SetTrackStatusResponse(expected);
        auto handler = TrackStatusHandler::Create(track);
        CHECK_EQ(handler->GetStatus(), TrackStatusHandler::Status::kNotRequested);
        CHECK_FALSE(handler->GetResponse().has_value());
        CHECK_FALSE(handler->GetError().has_value());

        session_mgr.AddHandler(subscriber, handler);
        CHECK(handler->IsRegistered());
        REQUIRE(WaitFor([&] { return handler->GetStatus() == TrackStatusHandler::Status::kOk; }));
        REQUIRE(handler->GetResponse().has_value());
        CHECK(handler->GetResponse().value() == expected);
        CHECK_FALSE(handler->GetError().has_value());
        session_mgr.RemoveHandler(subscriber, handler);
        CHECK_FALSE(handler->IsRegistered());

        REQUIRE(WaitFor(
          [subscriber_client = subscriber_client] { return !subscriber_client->GetClosedStreamIds().empty(); }));
        const auto closed_stream_ids = subscriber_client->GetClosedStreamIds();
        REQUIRE_EQ(closed_stream_ids.size(), 1);
        const auto stream_id = closed_stream_ids.front();
        CHECK(subscriber_client->CheckStreamState(stream_id)->contains(StreamClosedFlag::kFin));
        REQUIRE(WaitFor([&] { return server->WasStreamReset(stream_id).has_value(); }));
        CHECK(server->WasStreamReset(stream_id) == false);
        const auto connection = std::static_pointer_cast<PicoQuicConnection>(subscriber->GetDefaultConnection());
        CHECK(WaitFor([&] { return connection->GetStream(stream_id) == nullptr; }));
    };

    SUBCASE("Raw QUIC")
    {
        test_track_status("moq");
    }
    SUBCASE("WebTransport")
    {
        test_track_status("https");
    }
}

TEST_CASE("Integration - Deferred TRACK_STATUS response")
{
    auto session_mgr = MakeTestSessionManager();
    const auto server = MakeTestServer(session_mgr);
    const TrackStatusResponse expected{ .largest_location = messages::Location{ 1, 2 }, .track_properties = {} };
    server->SetTrackStatusResponse(expected);
    server->DeferTrackStatusReply();

    auto [subscriber, _] = MakeTestClient(session_mgr);
    const auto handler =
      TrackStatusHandler::Create({ TrackNamespace(std::vector<std::string>{ "track", "status" }), { 1 } });
    session_mgr.AddHandler(subscriber, handler);

    REQUIRE(WaitFor([&] { return server->HasDeferredTrackStatusReply(); }));
    REQUIRE(WaitFor([&] { return !server->GetClosedStreamIds().empty(); }));
    CHECK(server->WasStreamReset(server->GetClosedStreamIds().front()) == false);

    server->AcceptDeferredTrackStatus();
    REQUIRE(WaitFor([&] { return handler->GetStatus() == TrackStatusHandler::Status::kOk; }));
    CHECK(handler->GetResponse() == expected);
}

TEST_CASE("Integration - QMUX reconnect and verified transport")
{
    auto session_mgr = MakeTestSessionManager();
    auto server = MakeTestServer(session_mgr, true, std::nullopt, 8);
    for (int i = 0; i < 5; ++i) {
        auto [session, callbacks] = MakeTestClient(session_mgr, true, std::nullopt, "qmux");
        REQUIRE_EQ(session->GetStatus(), Session::Status::kReady);
        auto connection = session->GetDefaultConnection();
        CHECK_EQ(connection->GetProtocol(), Connection::Protocol::kQmux);
        session->Disconnect();
        REQUIRE(
          WaitFor([&connection]() { return connection->GetStatus() == Connection::Status::kRemoteRequestClose; }));
    }
}

TEST_CASE("Integration - QMUX peer shutdown disconnects the client")
{
    auto clients = MakeTestSessionManager();
    std::shared_ptr<Session> session;
    {
        auto servers = MakeTestSessionManager();
        auto server = MakeTestServer(servers, true);
        session = MakeTestClient(clients, true, std::nullopt, "qmux").first;
        REQUIRE_EQ(session->GetStatus(), Session::Status::kReady);
    }
    REQUIRE(WaitFor([&session]() {
        return session->GetStatus() == Session::Status::kNotConnected ||
               session->GetStatus() == Session::Status::kNotReady;
    }));
}

TEST_CASE("Integration - QMUX rejects multiple server shards")
{
    TransportConfig config;
    config.qmux_port = GetTestPort();
    config.quic_shards = 2;
    CHECK_THROWS(
      Transport::MakeServerTransport({ .host_or_ip = kIp, .port = GetTestPort() }, config, nullptr, nullptr));
}
