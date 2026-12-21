// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/connection.h"
#include "quicr/handlers/publish_fetch_handler.h"
#include "quicr/handlers/publish_track_handler.h"
#include "quicr/handlers/subscribe_track_handler.h"
#include "quicr/messages/message_serialisation.h"
#include "quicr/session.h"
#include "stream.h"

#include <doctest/doctest.h>

#include <chrono>
#include <functional>
#include <future>
#include <thread>
#include <tuple>

class TestPublishTrackHandler : public quicr::PublishTrackHandler
{
    TestPublishTrackHandler()
      : PublishTrackHandler({ {}, {} }, quicr::TrackMode::kDatagram, 0, 0, 0)
    {
    }

  public:
    static std::shared_ptr<TestPublishTrackHandler> Create()
    {
        return std::shared_ptr<TestPublishTrackHandler>(new TestPublishTrackHandler());
    }
};

TEST_CASE("Create Track Handler")
{
    CHECK_NOTHROW(quicr::PublishTrackHandler::Create({ {}, {} }, quicr::TrackMode::kDatagram, 0, 0, 0, { 0, 0 }));
    CHECK_NOTHROW(TestPublishTrackHandler::Create());
}

TEST_CASE("Publish Track Handler CanPublish")
{
    auto handler = quicr::PublishTrackHandler::Create({ {}, {} }, quicr::TrackMode::kDatagram, 0, 0, 0, { 0, 0 });

    CHECK_FALSE(handler->CanPublish());
}

TEST_CASE("Subscribe rendezvous timeout rejects negative durations")
{
    using namespace std::chrono_literals;
    auto handler = quicr::SubscribeTrackHandler::Create({ {}, {} }, 0);
    CHECK(handler->GetRendezvousTimeout() == 0ms);
    handler->SetRendezvousTimeout(30s);
    CHECK_THROWS_AS(handler->SetRendezvousTimeout(-1ms), std::invalid_argument);
    CHECK(handler->GetRendezvousTimeout() == 30s);
    handler->SetRendezvousTimeout(0ms);
    CHECK(handler->GetRendezvousTimeout() == 0ms);
}

class TestSubscribeTrackHandler : public quicr::SubscribeTrackHandler
{
  public:
    struct ReceivedStatus
    {
        uint64_t group_id;
        uint64_t object_id;
        uint8_t priority;
        quicr::ObjectStatus status;
        std::optional<quicr::Extensions> extensions;
        std::optional<quicr::Extensions> immutable_extensions;
    };

    TestSubscribeTrackHandler()
      : SubscribeTrackHandler({ {}, {} }, 0, quicr::messages::GroupOrder::kAscending)
    {
    }

    static std::shared_ptr<TestSubscribeTrackHandler> Create()
    {
        return std::shared_ptr<TestSubscribeTrackHandler>(new TestSubscribeTrackHandler());
    }

    void SetStatusForTest(Status status) { SetStatus(status); }

    void ObjectStatusReceived(const uint64_t group_id,
                              const uint64_t object_id,
                              const std::uint8_t priority,
                              const quicr::ObjectStatus status,
                              const std::optional<quicr::Extensions> extensions,
                              const std::optional<quicr::Extensions> immutable_extensions) override
    {
        last_status = { group_id, object_id, priority, status, extensions, immutable_extensions };
        status_received_count++;
    }

    void ObjectReceived(const quicr::ObjectHeaders& object_headers,
                        quicr::BytesSpan data,
                        std::optional<quicr::messages::StreamHeaderProperties> stream_mode) override
    {
        received_objects.push_back({ object_headers.group_id,
                                     object_headers.object_id,
                                     quicr::Bytes(data.begin(), data.end()),
                                     std::move(stream_mode),
                                     object_headers.priority });
    }

    void SubgroupEnded(std::uint64_t group_id, std::uint64_t subgroup_id, bool reset) override
    {
        ended_subgroups.emplace_back(group_id, subgroup_id, reset);
    }

    struct ReceivedObject
    {
        uint64_t group_id;
        uint64_t object_id;
        quicr::Bytes payload;
        std::optional<quicr::messages::StreamHeaderProperties> stream_mode;
        std::optional<std::uint8_t> priority;
    };

    std::optional<ReceivedStatus> last_status;
    int status_received_count{ 0 };
    std::vector<ReceivedObject> received_objects;
    std::vector<std::tuple<std::uint64_t, std::uint64_t, bool>> ended_subgroups;
};

TEST_CASE("Subscribe status and priority support concurrent access")
{
    TestSubscribeTrackHandler subscribe;

    std::thread writer([&] {
        for (std::uint16_t value = 0; value < 1000; ++value) {
            subscribe.SetSubscriberPriority(static_cast<std::uint8_t>(value));
            subscribe.SetStatusForTest(quicr::SubscribeTrackHandler::Status::kPendingResponse);
        }
    });
    std::thread reader([&] {
        for (std::uint16_t value = 0; value < 1000; ++value) {
            static_cast<void>(subscribe.GetSubscriberPriority());
            static_cast<void>(subscribe.GetStatus());
        }
    });

    writer.join();
    reader.join();
}

TEST_CASE("Datagrams that inherit their priority are given the publisher's default")
{
    auto handler = TestSubscribeTrackHandler::Create();
    handler->SetPublisherDefaultPriority(37);

    quicr::messages::ObjectDatagram object{};
    object.group_id = 1;
    object.object_id = 2;
    object.payload = { 0xAA };
    quicr::Bytes object_bytes;
    object_bytes << object;
    handler->DgramDataRecv(std::make_shared<std::vector<uint8_t>>(object_bytes.begin(), object_bytes.end()));

    quicr::messages::ObjectDatagramStatus status{};
    status.group_id = 1;
    status.object_id = 3;
    status.status = quicr::ObjectStatus::kDoesNotExist;
    quicr::Bytes status_bytes;
    status_bytes << status;
    handler->DgramDataRecv(std::make_shared<std::vector<uint8_t>>(status_bytes.begin(), status_bytes.end()));

    REQUIRE_EQ(handler->received_objects.size(), 1);
    CHECK_EQ(handler->received_objects.front().priority, std::optional<std::uint8_t>{ 37 });
    REQUIRE(handler->last_status.has_value());
    CHECK_EQ(handler->last_status->priority, 37);
}

TEST_CASE("Subscribe Track Handler ObjectStatusReceived - kDoesNotExist")
{
    auto handler = TestSubscribeTrackHandler::Create();

    // Create an ObjectDatagramStatus message
    quicr::messages::ObjectDatagramStatus status_msg;
    status_msg.track_alias = 0x1234;
    status_msg.group_id = 100;
    status_msg.object_id = 50;
    status_msg.publisher_priority = 5;
    status_msg.status = quicr::ObjectStatus::kDoesNotExist;

    // Serialize the message
    quicr::Bytes buffer;
    buffer << status_msg;

    // Call DgramDataRecv with the serialized data
    auto data = std::make_shared<std::vector<uint8_t>>(buffer.begin(), buffer.end());
    handler->DgramDataRecv(data);

    // Verify the callback was invoked with correct parameters
    REQUIRE(handler->last_status.has_value());
    CHECK_EQ(handler->last_status->group_id, 100);
    CHECK_EQ(handler->last_status->object_id, 50);
    CHECK_EQ(handler->last_status->status, quicr::ObjectStatus::kDoesNotExist);
    CHECK_EQ(handler->status_received_count, 1);
}

TEST_CASE("Subscribe Track Handler ObjectStatusReceived - kEndOfGroup")
{
    auto handler = TestSubscribeTrackHandler::Create();

    quicr::messages::ObjectDatagramStatus status_msg;
    status_msg.track_alias = 0x5678;
    status_msg.group_id = 200;
    status_msg.object_id = 10;
    status_msg.publisher_priority = 3;
    status_msg.status = quicr::ObjectStatus::kEndOfGroup;

    quicr::Bytes buffer;
    buffer << status_msg;

    auto data = std::make_shared<std::vector<uint8_t>>(buffer.begin(), buffer.end());
    handler->DgramDataRecv(data);

    REQUIRE(handler->last_status.has_value());
    CHECK_EQ(handler->last_status->group_id, 200);
    CHECK_EQ(handler->last_status->object_id, 10);
    CHECK_EQ(handler->last_status->status, quicr::ObjectStatus::kEndOfGroup);
}

TEST_CASE("Subscribe Track Handler ObjectStatusReceived - kEndOfTrack")
{
    auto handler = TestSubscribeTrackHandler::Create();

    quicr::messages::ObjectDatagramStatus status_msg;
    status_msg.track_alias = 0xABCD;
    status_msg.group_id = 999;
    status_msg.object_id = 0;
    status_msg.publisher_priority = 1;
    status_msg.status = quicr::ObjectStatus::kEndOfTrack;

    quicr::Bytes buffer;
    buffer << status_msg;

    auto data = std::make_shared<std::vector<uint8_t>>(buffer.begin(), buffer.end());
    handler->DgramDataRecv(data);

    REQUIRE(handler->last_status.has_value());
    CHECK_EQ(handler->last_status->group_id, 999);
    CHECK_EQ(handler->last_status->object_id, 0);
    CHECK_EQ(handler->last_status->status, quicr::ObjectStatus::kEndOfTrack);
}

TEST_CASE("Subscribe Track Handler ObjectStatusReceived with extensions")
{
    auto handler = TestSubscribeTrackHandler::Create();

    quicr::messages::ObjectDatagramStatus status_msg;
    status_msg.track_alias = 0x1111;
    status_msg.group_id = 42;
    status_msg.object_id = 7;
    status_msg.publisher_priority = 2;
    status_msg.status = quicr::ObjectStatus::kDoesNotExist;
    // Add extensions to trigger type 0x05 instead of 0x04
    status_msg.extensions = quicr::Extensions{ { 0x1, { { 0xAA, 0xBB } } } };

    quicr::Bytes buffer;
    buffer << status_msg;

    // Verify properties.
    const auto properties = quicr::messages::DatagramHeaderProperties(buffer.front());
    CHECK(properties.status);
    CHECK(properties.extensions);

    auto data = std::make_shared<std::vector<uint8_t>>(buffer.begin(), buffer.end());
    handler->DgramDataRecv(data);

    REQUIRE(handler->last_status.has_value());
    CHECK_EQ(handler->last_status->group_id, 42);
    CHECK_EQ(handler->last_status->object_id, 7);
    CHECK_EQ(handler->last_status->status, quicr::ObjectStatus::kDoesNotExist);
    // Verify extensions were received
    REQUIRE(handler->last_status->extensions.has_value());
    REQUIRE(handler->last_status->extensions->contains(0x1));
    CHECK_EQ(handler->last_status->extensions->at(0x1).size(), 1);
    CHECK_EQ(handler->last_status->extensions->at(0x1)[0], quicr::Bytes({ 0xAA, 0xBB }));
}

class TestConnection : public quicr::Connection
{
  public:
    explicit TestConnection(std::uint64_t id = 1)
      : Connection(id)
    {
    }
};

class TestStream : public quicr::Stream
{
  public:
    TestStream(uint64_t id, const std::shared_ptr<quicr::Connection>& connection)
      : Stream(id, connection)
    {
    }
};

class TestTransport : public quicr::Transport
{
  public:
    quicr::TransportStatus Status() const override { return quicr::TransportStatus::kReady; }
    std::shared_ptr<quicr::Connection> Start() override { return nullptr; }
    std::shared_ptr<quicr::Connection> Connect(const quicr::TransportRemote&) override { return nullptr; }
    void Close(const std::shared_ptr<quicr::Connection>&, quicr::AppReasonForClose reason) override
    {
        connection_close_reason = reason;
    }
    void CloseStream(const std::shared_ptr<quicr::Stream>& stream, quicr::StreamOperation operation) override
    {
        closed_stream = stream;
        close_operation = operation;
        if (operation == quicr::StreamOperation::kReset) {
            reset_streams.push_back(stream->GetStreamId());
        }
    }
    bool Enqueue(const std::shared_ptr<quicr::Connection>&,
                 const std::shared_ptr<quicr::Stream>& stream,
                 std::shared_ptr<const std::vector<uint8_t>> bytes,
                 uint8_t,
                 uint32_t,
                 EnqueueFlags flags) override
    {
        if (++enqueue_count == fail_enqueue) {
            return false;
        }
        if (stream && bytes) {
            auto& data = stream_data[stream->GetStreamId()];
            data.insert(data.end(), bytes->begin(), bytes->end());
            if (stream->GetStreamId() == 0 && !bytes->empty() &&
                bytes->front() == static_cast<std::uint8_t>(quicr::messages::ControlMessageType::kPublishDone)) {
                reset_streams_at_publish_done = reset_streams;
                publish_done_closes_stream = flags.close_stream;
            }
        }
        return true;
    }
    void EnqueueDatagram(const std::shared_ptr<quicr::Connection>&,
                         std::shared_ptr<const std::vector<uint8_t>>,
                         uint8_t,
                         uint32_t) override
    {
    }
    std::shared_ptr<const std::vector<uint8_t>> Dequeue(const std::shared_ptr<quicr::Connection>&) override
    {
        return nullptr;
    }
    int CloseWebTransportSession(const std::shared_ptr<quicr::Connection>&, uint32_t, const char*) override
    {
        return 0;
    }
    int DrainWebTransportSession(const std::shared_ptr<quicr::Connection>&) override { return 0; }
    std::shared_ptr<quicr::Stream> CreateDataStream(const std::shared_ptr<quicr::Connection>& connection,
                                                    uint8_t,
                                                    std::shared_ptr<quicr::QuicStreamTxMetrics>) override
    {
        if (create_data_stream_hook) {
            create_data_stream_hook();
        }
        last_data_stream = std::make_shared<TestStream>(2 + 4 * created_streams++, connection);
        return last_data_stream;
    }
    std::shared_ptr<quicr::Stream> CreateControlStream(const std::shared_ptr<quicr::Connection>& connection) override
    {
        return std::make_shared<TestStream>(2, connection);
    }
    std::shared_ptr<quicr::Stream> CreateRequestStream(const std::shared_ptr<quicr::Connection>& connection) override
    {
        if (create_request_stream_hook) {
            create_request_stream_hook();
        }
        return std::make_shared<TestStream>(0, connection);
    }

    void RunDeferredReplies()
    {
        auto replies = std::move(deferred_replies_);
        for (auto& reply : replies) {
            reply();
        }
    }

    std::optional<quicr::AppReasonForClose> connection_close_reason;
    std::shared_ptr<quicr::Stream> closed_stream;
    std::optional<quicr::StreamOperation> close_operation;
    int enqueue_count{ 0 };
    int fail_enqueue{ -1 };
    int created_streams{ 0 };
    std::shared_ptr<quicr::Stream> last_data_stream;
    std::map<std::uint64_t, quicr::Bytes> stream_data;
    std::vector<std::uint64_t> reset_streams;
    std::optional<std::vector<std::uint64_t>> reset_streams_at_publish_done;
    bool publish_done_closes_stream{ false };
    std::function<void()> create_data_stream_hook;
    std::function<void()> create_request_stream_hook;

  private:
    void QueueDeferredReply(std::function<void()>&& reply) override { deferred_replies_.push_back(std::move(reply)); }

    std::vector<std::function<void()>> deferred_replies_;
};

class DeferredPublishCallbacks : public quicr::Session::ClientCallbacks
{
  public:
    using PublishReply = quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode>;

    PublishReply PublishReceived(const std::shared_ptr<quicr::Session>&,
                                 const quicr::RequestInfo& request,
                                 const quicr::PublishAttributes& attributes,
                                 std::weak_ptr<quicr::SubscribeNamespaceHandler>) override
    {
        publish_request = request;
        publish_attributes.emplace(attributes);
        return PublishReply::Defer(
          [this](PublishReply::CompletionType&& complete) { publish_completion = std::move(complete); });
    }

    std::optional<quicr::RequestInfo> publish_request;
    std::optional<quicr::PublishAttributes> publish_attributes;
    PublishReply::CompletionType publish_completion;
};

class BindingPublishCallbacks : public quicr::Session::ClientCallbacks
{
  public:
    quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> PublishReceived(
      const std::shared_ptr<quicr::Session>& session,
      const quicr::RequestInfo& request,
      const quicr::PublishAttributes& attributes,
      std::weak_ptr<quicr::SubscribeNamespaceHandler>) override
    {
        session->BindSubscriberTrack(request, attributes, handler);
        bound_request_id = handler->GetRequestId();
        new_group_requested = handler->RequestNewGroup();
        return quicr::PublishResponse{};
    }

    const std::shared_ptr<quicr::SubscribeTrackHandler> handler =
      quicr::SubscribeTrackHandler::Create({ {}, {} }, 0, std::nullopt);
    std::optional<std::uint64_t> bound_request_id;
    bool new_group_requested = false;
};

class AcceptSubscribeCallbacks : public quicr::Session::ServerCallbacks
{
  public:
    quicr::Reply<quicr::SubscribeResponse, quicr::RequestErrorCode> SubscribeReceived(
      const std::shared_ptr<quicr::Session>&,
      const quicr::RequestInfo&,
      const quicr::FullTrackName&,
      const quicr::SubscribeAttributes&) override
    {
        return quicr::SubscribeResponse{};
    }
};

class TestStreamPublishTrackHandler : public quicr::PublishTrackHandler
{
  public:
    explicit TestStreamPublishTrackHandler(
      std::optional<quicr::messages::StreamHeaderProperties> stream_mode = std::nullopt)
      : PublishTrackHandler({ {}, {} }, quicr::TrackMode::kStream, 0, 0, 1000, stream_mode)
    {
    }

    void SubgroupCancelled(std::uint64_t group_id, std::uint64_t subgroup_id) override
    {
        cancelled.emplace_back(group_id, subgroup_id);
    }

    std::vector<std::pair<std::uint64_t, std::uint64_t>> cancelled;

    bool HasRequest() const { return GetRequest() != nullptr; }
};

static std::shared_ptr<quicr::Session>
CreateTestSession(const std::shared_ptr<TestTransport>& transport,
                  std::shared_ptr<quicr::Session::ClientCallbacks> callbacks = nullptr)
{
    quicr::ClientConfig config;
    config.connect_uri = "moq://localhost:4443";
    auto session =
      quicr::Session::Create(config, transport, std::make_shared<TestConnection>(), std::move(callbacks), nullptr);
    session->GetDefaultConnection()->SetDelegate(session);
    const auto connection = session->GetDefaultConnection();
    connection->RecordSetupReceived();
    connection->SetStatus(quicr::Connection::Status::kReady);
    transport->enqueue_count = 0;
    transport->stream_data.clear();
    return session;
}

static std::shared_ptr<quicr::Session>
CreateTestServerSession(const std::shared_ptr<TestTransport>& transport,
                        std::shared_ptr<quicr::Session::ServerCallbacks> callbacks)
{
    auto session = quicr::Session::Create(
      quicr::ServerConfig{}, transport, std::make_shared<TestConnection>(), std::move(callbacks), nullptr);
    session->GetDefaultConnection()->SetDelegate(session);
    return session;
}

TEST_CASE("An unbound in-flight receive stream still ends its subgroup")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = TestSubscribeTrackHandler::Create();
    auto stream = std::make_shared<TestStream>(2, session->GetDefaultConnection());
    stream->rx_handler = handler;
    stream->rx_parse.subgroup = { 7, 11 };

    session->GetDefaultConnection()->OnStreamClosed(stream, quicr::StreamClosedFlag::kFin);

    CHECK(handler->ended_subgroups == std::vector<std::tuple<std::uint64_t, std::uint64_t, bool>>{ { 7, 11, false } });
}

TEST_CASE("Invalid client URIs fail local SETUP")
{
    using namespace quicr;

    auto transport = std::make_shared<TestTransport>();
    auto connection = std::make_shared<TestConnection>();
    ClientConfig config;
    SUBCASE("Empty URI") {}
    SUBCASE("Malformed URI")
    {
        config.connect_uri = "moq://";
    }
    auto session = Session::Create(config, transport, connection, nullptr, nullptr);
    connection->SetDelegate(session);
    connection->RecordSetupReceived();
    connection->SetStatus(Connection::Status::kReady);

    CHECK(session->GetStatus() == Session::Status::kInvalidParams);
    CHECK(transport->connection_close_reason == AppReasonForClose::kInternalError);
    CHECK_EQ(transport->enqueue_count, 0);
    CHECK_FALSE(connection->IsSetupComplete());
}

TEST_CASE("New requests require a ready transport and local SETUP")
{
    using namespace quicr;

    auto transport = std::make_shared<TestTransport>();
    auto connection = std::make_shared<TestConnection>();
    auto session = Session::Create(ClientConfig{}, transport, connection, nullptr, nullptr);
    bool created_request_stream = false;
    transport->create_request_stream_hook = [&] { created_request_stream = true; };

    SUBCASE("Transport is connecting") {}
    SUBCASE("Transport is ready but local SETUP has not been sent")
    {
        connection->SetStatus(Connection::Status::kReady);
    }
    SUBCASE("Setup completed and the transport disconnected")
    {
        connection->RecordSetupSent();
        connection->RecordSetupReceived();
        connection->SetStatus(Connection::Status::kDisconnected);
    }

    auto subscribe = TestSubscribeTrackHandler::Create();
    auto subscribe_namespace = SubscribeNamespaceHandler::Create({}, SubscribeNamespaceHandler::Mode::kNamespaces);
    auto publish = std::make_shared<TestStreamPublishTrackHandler>();
    auto publish_namespace = PublishNamespaceHandler::Create({});
    auto fetch = FetchTrackHandler::Create({}, 0, {}, {});
    auto track_status = TrackStatusHandler::Create({});

    CHECK_THROWS_AS(session->SubscribeTrack(subscribe), std::logic_error);
    CHECK_THROWS_AS(session->SubscribeNamespace(subscribe_namespace), std::logic_error);
    CHECK_THROWS_AS(session->PublishTrack(publish), std::logic_error);
    CHECK_THROWS_AS(session->PublishNamespace(publish_namespace), std::logic_error);
    CHECK_THROWS_AS(session->FetchTrack(fetch), std::logic_error);
    CHECK_THROWS_AS(session->RequestTrackStatus(track_status), std::logic_error);
    CHECK_FALSE(subscribe->IsRegistered());
    CHECK_FALSE(subscribe_namespace->IsRegistered());
    CHECK_FALSE(publish->IsRegistered());
    CHECK_FALSE(publish_namespace->IsRegistered());
    CHECK_FALSE(fetch->IsRegistered());
    CHECK_FALSE(track_status->IsRegistered());
    CHECK_FALSE(fetch->GetTrackAlias());
    CHECK_FALSE(created_request_stream);
    CHECK_EQ(transport->enqueue_count, 0);
}

TEST_CASE("Requests can be sent from the pending peer SETUP callback")
{
    using namespace quicr;

    class PendingSetupCallbacks final : public Session::ClientCallbacks
    {
      public:
        void StatusChanged(const std::shared_ptr<Session>& session, Session::Status status) override
        {
            if (status != Session::Status::kPendingPeerSetup) {
                return;
            }

            CHECK_FALSE(session->GetDefaultConnection()->IsSetupComplete());
            CHECK_NOTHROW(session->SubscribeTrack(TestSubscribeTrackHandler::Create()));
            CHECK_NOTHROW(session->SubscribeNamespace(
              SubscribeNamespaceHandler::Create({}, SubscribeNamespaceHandler::Mode::kNamespaces)));
            CHECK_NOTHROW(session->PublishTrack(std::make_shared<TestStreamPublishTrackHandler>()));
            CHECK_NOTHROW(session->PublishNamespace(PublishNamespaceHandler::Create({})));
            CHECK_NOTHROW(session->FetchTrack(FetchTrackHandler::Create({}, 0, {}, {})));
            CHECK_NOTHROW(session->RequestTrackStatus(TrackStatusHandler::Create({})));
        }
    };

    auto transport = std::make_shared<TestTransport>();
    auto connection = std::make_shared<TestConnection>();
    ClientConfig config;
    config.connect_uri = "moq://localhost:4443";
    auto session = Session::Create(config, transport, connection, std::make_shared<PendingSetupCallbacks>(), nullptr);
    connection->SetDelegate(session);
    connection->SetStatus(Connection::Status::kReady);

    CHECK_EQ(transport->enqueue_count, 7);
    CHECK(session->GetStatus() == Session::Status::kPendingPeerSetup);
}

TEST_CASE("Connection teardown removes a request registered while its stream is created")
{
    using namespace quicr;

    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto connection = session->GetDefaultConnection();
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();
    std::thread close_thread;

    transport->create_request_stream_hook = [&] {
        close_thread = std::thread([&] { connection->SetStatus(Connection::Status::kDisconnected); });
        while (connection->GetStatus() != Connection::Status::kDisconnected) {
            std::this_thread::yield();
        }
    };

    session->PublishTrack(handler);
    close_thread.join();

    CHECK_FALSE(handler->HasRequest());
    CHECK(handler->GetStatus() == PublishTrackHandler::Status::kNotConnected);
}

TEST_CASE("Publishing retains framing for each subgroup stream")
{
    using namespace quicr;
    using namespace quicr::messages;
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();
    handler->SetTrackAlias(0);
    session->PublishTrack(handler);
    transport->enqueue_count = 0;
    transport->stream_data.clear();
    handler->SetStatus(PublishTrackHandler::Status::kOk);
    const StreamHeaderProperties custom{ false, SubgroupIdType::kExplicit, false, false, true };
    const Bytes payload{ 0xAA };
    ObjectHeaders headers{};
    headers.subgroup_id = 1;
    REQUIRE(handler->PublishObject(headers, payload, custom) == PublishTrackHandler::PublishObjectStatus::kOk);

    SUBCASE("Interleaved subgroups keep their own framing")
    {
        headers.subgroup_id = 2;
        REQUIRE(handler->PublishObject(headers, payload) == PublishTrackHandler::PublishObjectStatus::kOk);
        headers.object_id = 1;
        for (const auto subgroup : { 1, 2 }) {
            headers.subgroup_id = subgroup;
            REQUIRE(handler->PublishObject(headers, payload) == PublishTrackHandler::PublishObjectStatus::kOk);
        }
        CHECK(transport->created_streams == 2);
    }
    SUBCASE("Reject changing any header flag before emitting an object")
    {
        const std::vector<StreamHeaderProperties> changes{
            { true, SubgroupIdType::kExplicit, false, false, true },
            { false, SubgroupIdType::kIsZero, false, false, true },
            { false, SubgroupIdType::kExplicit, true, false, true },
            { false, SubgroupIdType::kExplicit, false, true, true },
            { false, SubgroupIdType::kExplicit, false, false, false },
        };
        headers.object_id = 1;
        for (const auto& changed : changes) {
            CHECK_THROWS_AS(static_cast<void>(handler->PublishObject(headers, payload, changed)),
                            std::invalid_argument);
        }
        CHECK(transport->enqueue_count == 1);
        CHECK(transport->created_streams == 1);
        REQUIRE(handler->PublishObject(headers, payload, custom) == PublishTrackHandler::PublishObjectStatus::kOk);
    }

    for (const auto& [_, wire] : transport->stream_data) {
        StreamBuffer<std::uint8_t> buffer;
        buffer.Push(BytesSpan{ wire });
        StreamHeaderSubGroup header{};
        const bool parsed_header = buffer >> header;
        REQUIRE(parsed_header);
        REQUIRE(header.subgroup_id.has_value());
        CHECK(header.properties->extensions == (*header.subgroup_id == 2));
        for (std::uint64_t id = 0; id < 2; ++id) {
            StreamSubGroupObject object{};
            object.properties.emplace(*header.properties);
            const bool parsed_object = buffer >> object;
            REQUIRE(parsed_object);
            CHECK(object.object_delta == 0);
            CHECK(object.payload == payload);
            CHECK(object.object_status == ObjectStatus::kAvailable);
        }
        CHECK(buffer.Empty());
    }
}

TEST_CASE("Publishing keeps one priority per subgroup stream")
{
    using namespace quicr;
    using namespace quicr::messages;
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();
    handler->SetTrackAlias(0);
    session->PublishTrack(handler);
    transport->enqueue_count = 0;
    transport->stream_data.clear();
    handler->SetStatus(PublishTrackHandler::Status::kOk);
    handler->SetPublisherPriority(5);
    const Bytes payload{ 0xAA };

    REQUIRE(handler->PublishObject({ .group_id = 0, .object_id = 0, .subgroup_id = 1, .priority = 7 }, payload) ==
            PublishTrackHandler::PublishObjectStatus::kOk);
    REQUIRE(handler->PublishObject({ .group_id = 0, .object_id = 1, .subgroup_id = 1 }, payload) ==
            PublishTrackHandler::PublishObjectStatus::kOk);
    CHECK_THROWS_AS(static_cast<void>(handler->PublishObject(
                      { .group_id = 0, .object_id = 2, .subgroup_id = 1, .priority = 9 }, payload)),
                    std::invalid_argument);
    CHECK(transport->enqueue_count == 2);
    CHECK(handler->GetLargestLocation() == Location{ .group = 0, .object = 1 });
    REQUIRE(handler->PublishObject({ .group_id = 0, .object_id = 0, .subgroup_id = 2 }, payload) ==
            PublishTrackHandler::PublishObjectStatus::kOk);

    std::map<std::uint64_t, unsigned> priority_by_subgroup;
    for (const auto& [_, wire] : transport->stream_data) {
        StreamBuffer<std::uint8_t> buffer;
        buffer.Push(BytesSpan{ wire });
        StreamHeaderSubGroup header{};
        const bool parsed_header = buffer >> header;
        REQUIRE(parsed_header);
        REQUIRE(header.subgroup_id.has_value());
        REQUIRE(header.publisher_priority.has_value());
        priority_by_subgroup[*header.subgroup_id] = *header.publisher_priority;
    }
    CHECK(priority_by_subgroup == std::map<std::uint64_t, unsigned>{ { 1, 7 }, { 2, 5 } });
}

TEST_CASE("Reject an explicit priority when using default priority")
{
    using namespace quicr;
    using namespace quicr::messages;
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    constexpr StreamHeaderProperties default_priority{ true, SubgroupIdType::kExplicit, false, true, true };
    const auto publish = [&](std::optional<StreamHeaderProperties> handler_stream_mode) {
        auto handler = std::make_shared<TestStreamPublishTrackHandler>(handler_stream_mode);
        handler->SetTrackAlias(0);
        session->PublishTrack(handler);
        transport->enqueue_count = 0;
        handler->SetStatus(PublishTrackHandler::Status::kOk);
        return handler;
    };
    const Bytes payload{ 0xAA };
    const ObjectHeaders with_priority{ .group_id = 0, .object_id = 1, .subgroup_id = 1, .priority = 0 };

    SUBCASE("Explicit throws")
    {
        auto handler = publish(std::nullopt);
        CHECK_THROWS_AS(static_cast<void>(handler->PublishObject(with_priority, payload, default_priority)),
                        std::invalid_argument);
        CHECK(transport->created_streams == 0);
    }
    SUBCASE("Matching default still throws")
    {
        auto handler = publish(default_priority);
        CHECK_THROWS_AS(static_cast<void>(handler->PublishObject(with_priority, payload)), std::invalid_argument);
        CHECK(transport->created_streams == 0);
    }
    SUBCASE("Altering a subgroup throws")
    {
        auto handler = publish(default_priority);
        REQUIRE(handler->PublishObject({ .group_id = 0, .object_id = 0, .subgroup_id = 1 }, payload) ==
                PublishTrackHandler::PublishObjectStatus::kOk);
        CHECK_THROWS_AS(static_cast<void>(handler->PublishObject(with_priority, payload)), std::invalid_argument);
        CHECK(transport->enqueue_count == 1);
    }
}

class TestSubscribeNamespaceHandler : public quicr::SubscribeNamespaceHandler
{
  public:
    TestSubscribeNamespaceHandler()
      : SubscribeNamespaceHandler({}, Mode::kNamespaces)
    {
    }

    using SubscribeNamespaceHandler::RequestOkReceived;

    void StatusChanged(Status status) override
    {
        CHECK(GetStatus() == status);
        statuses.push_back(status);
    }

    std::vector<Status> statuses;
};

TEST_CASE("UnsubscribeNamespace cancels the request stream")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestSubscribeNamespaceHandler>();
    session->SubscribeNamespace(handler);
    SUBCASE("Accepted subscription")
    {
        handler->RequestOkReceived({});
        REQUIRE(handler->GetStatus() == quicr::SubscribeNamespaceHandler::Status::kOk);
    }
    SUBCASE("Pending subscription") {}
    handler->statuses.clear();

    session->UnsubscribeNamespace(handler);

    REQUIRE(transport->closed_stream);
    CHECK(transport->close_operation == quicr::StreamOperation::kCancel);
    CHECK(handler->GetStatus() == quicr::SubscribeNamespaceHandler::Status::kNotSubscribed);
    CHECK_FALSE(handler->IsRegistered());
    REQUIRE(handler->statuses.size() == 1);
    CHECK(handler->statuses.front() == quicr::SubscribeNamespaceHandler::Status::kNotSubscribed);

    transport->closed_stream.reset();
    session->UnsubscribeNamespace(handler);
    CHECK_FALSE(transport->closed_stream);
    CHECK(handler->statuses.size() == 1);
}

TEST_CASE("Publishing reports rejected subgroup enqueues")
{
    using Status = quicr::PublishTrackHandler::PublishObjectStatus;
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();
    session->PublishTrack(handler);
    handler->SetStatus(quicr::PublishTrackHandler::Status::kOk);
    transport->enqueue_count = 0;
    quicr::ObjectHeaders headers{};
    const quicr::Bytes payload{ 1 };
    headers.payload_length = payload.size();
    REQUIRE(handler->PublishObject(headers, payload) == Status::kOk);

    SUBCASE("Enqueue rejects the object")
    {
        transport->fail_enqueue = transport->enqueue_count + 1;
        headers.object_id++;
        CHECK(handler->PublishObject(headers, payload) == Status::kSubgroupClosed);
    }
    SUBCASE("Forwarding enqueue rejects the object")
    {
        transport->fail_enqueue = transport->enqueue_count + 1;
        CHECK(handler->ForwardPublishedData(false, 0, 0, std::make_shared<quicr::Bytes>(payload)) ==
              Status::kSubgroupClosed);
    }
}

TEST_CASE("Unpublish waits for an in-flight publication, then ends its subgroup")
{
    using namespace std::chrono_literals;
    using Status = quicr::PublishTrackHandler::PublishObjectStatus;

    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();
    handler->SetTrackAlias(0);
    session->PublishTrack(handler);
    handler->SetStatus(quicr::PublishTrackHandler::Status::kOk);

    std::promise<void> entered_create_stream;
    auto entered_create_stream_future = entered_create_stream.get_future();
    std::promise<void> continue_create_stream;
    auto continue_create_stream_future = continue_create_stream.get_future().share();
    transport->create_data_stream_hook = [&] {
        entered_create_stream.set_value();
        continue_create_stream_future.wait();
    };

    quicr::ObjectHeaders headers{};
    const quicr::Bytes payload{ 1 };
    headers.payload_length = payload.size();
    auto publication = std::async(std::launch::async, [&] { return handler->PublishObject(headers, payload); });
    while (entered_create_stream_future.wait_for(0s) != std::future_status::ready &&
           publication.wait_for(0s) != std::future_status::ready) {
        std::this_thread::yield();
    }
    const bool entered = entered_create_stream_future.wait_for(0s) == std::future_status::ready;
    if (!entered) {
        CHECK(entered);
        CHECK(publication.get() == Status::kOk);
        return;
    }

    auto removal = std::async(std::launch::async, [&] { session->UnpublishTrack(handler); });
    const bool removal_waited_for_publication = removal.wait_for(50ms) == std::future_status::timeout;
    const bool request_kept_during_publication = handler->HasRequest();

    continue_create_stream.set_value();
    const auto publication_status = publication.get();
    removal.get();

    CHECK(removal_waited_for_publication);
    CHECK(request_kept_during_publication);
    CHECK(publication_status == Status::kOk);
    CHECK_FALSE(handler->HasRequest());
    REQUIRE(transport->created_streams == 1);
    CHECK_EQ(transport->reset_streams, std::vector{ transport->last_data_stream->GetStreamId() });
}

TEST_CASE("A subgroup the subscriber cancels is reported and not reopened")
{
    using Status = quicr::PublishTrackHandler::PublishObjectStatus;
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();
    session->PublishTrack(handler);
    handler->SetStatus(quicr::PublishTrackHandler::Status::kOk);
    quicr::ObjectHeaders headers{};
    const quicr::Bytes payload{ 1 };
    headers.payload_length = payload.size();
    REQUIRE(handler->PublishObject(headers, payload) == Status::kOk);
    REQUIRE(transport->created_streams == 1);

    session->GetDefaultConnection()->OnStreamClosed(transport->last_data_stream, quicr::StreamClosedFlag::kStopSending);
    CHECK(handler->cancelled == std::vector<std::pair<std::uint64_t, std::uint64_t>>{ { 0, 0 } });

    // The transport has reset the stream, so it rejects the subgroup's next object; no new stream is opened for it.
    transport->fail_enqueue = transport->enqueue_count + 1;
    headers.object_id++;
    CHECK(handler->PublishObject(headers, payload) == Status::kSubgroupClosed);
    CHECK(transport->created_streams == 1);
}

TEST_CASE("A peer stopping a stream whose publisher is gone is ignored")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();
    session->PublishTrack(handler);
    handler->SetStatus(quicr::PublishTrackHandler::Status::kOk);
    quicr::ObjectHeaders headers{};
    const quicr::Bytes payload{ 1 };
    headers.payload_length = payload.size();
    REQUIRE(handler->PublishObject(headers, payload) == quicr::PublishTrackHandler::PublishObjectStatus::kOk);
    const auto stream = transport->last_data_stream;

    session->UnpublishTrack(handler);
    const std::weak_ptr<quicr::PublishTrackHandler> released = handler;
    handler.reset();
    REQUIRE(released.expired());

    CHECK_NOTHROW(session->GetDefaultConnection()->OnStreamClosed(stream, quicr::StreamClosedFlag::kStopSending));
}

TEST_CASE("Fetch closure is terminal")
{
    using Status = quicr::PublishTrackHandler::PublishObjectStatus;
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = quicr::PublishFetchHandler::Create({ {}, {} }, 0, quicr::messages::GroupOrder::kAscending, 1000);
    const auto request_stream = std::make_shared<TestStream>(0, session->GetDefaultConnection());
    auto request = quicr::messages::Message{}.PrependType(quicr::messages::ControlMessageType::kFetch).ReserveLength();
    request.Append(quicr::UintVar(0))
      .Append(quicr::messages::FetchType::kStandalone)
      .Append(quicr::TrackNamespace{})
      .Append(quicr::Bytes{})
      .Append(quicr::messages::Location{})
      .Append(quicr::messages::Location{})
      .Append(quicr::messages::Parameters{}.Add(quicr::messages::ParameterType::kSubscriberPriority, 0));
    {
        std::lock_guard lock(request_stream->rx_mutex);
        request_stream->rx_data.Push(std::span<const uint8_t>(*request.ToBytes()));
    }
    session->GetDefaultConnection()->OnRecvStream(request_stream);
    session->BindFetchTrack({ session->GetDefaultConnection()->GetID(), 0 }, handler);
    quicr::ObjectHeaders headers{};
    const quicr::Bytes payload{ 1 };
    headers.payload_length = payload.size();
    int expected_streams = 1;
    SUBCASE("Header rejected")
    {
        transport->fail_enqueue = 1;
    }
    SUBCASE("Object rejected")
    {
        transport->fail_enqueue = 2;
    }
    SUBCASE("Completed before first object")
    {
        session->UnbindFetchTrack(handler);
        CHECK_FALSE(handler->IsRegistered());
        expected_streams = 0;
    }
    SUBCASE("Completed after an object")
    {
        REQUIRE(handler->PublishObject(headers, payload) == Status::kOk);
        session->UnbindFetchTrack(handler);
        CHECK_FALSE(handler->IsRegistered());
    }
    SUBCASE("Cancelled by peer")
    {
        REQUIRE(handler->PublishObject(headers, payload) == Status::kOk);
        session->GetDefaultConnection()->OnStreamClosed(request_stream, quicr::StreamClosedFlag::kReset);
        CHECK(handler->GetStatus() == quicr::PublishTrackHandler::Status::kUnsubscribed);
        CHECK(transport->closed_stream == transport->last_data_stream);
        CHECK(transport->close_operation == quicr::StreamOperation::kReset);
        REQUIRE(handler->IsRegistered());
        session->UnbindFetchTrack(handler);
        CHECK_FALSE(handler->IsRegistered());
    }
    CHECK(handler->PublishObject(headers, payload) == Status::kFetchClosed);
    const auto attempts = transport->enqueue_count;
    CHECK(handler->PublishObject(headers, payload) == Status::kFetchClosed);
    CHECK(transport->enqueue_count == attempts);
    CHECK(transport->created_streams == expected_streams);
}

TEST_CASE("Connection cleanup removes its fetch request handler")
{
    using Status = quicr::PublishTrackHandler::PublishObjectStatus;
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = quicr::PublishFetchHandler::Create({ {}, {} }, 0, quicr::messages::GroupOrder::kAscending, 1000);
    const auto connection = session->GetDefaultConnection();
    const auto request_stream = std::make_shared<TestStream>(0, connection);
    auto request = quicr::messages::Message{}.PrependType(quicr::messages::ControlMessageType::kFetch).ReserveLength();
    request.Append(quicr::UintVar(0))
      .Append(quicr::messages::FetchType::kStandalone)
      .Append(quicr::TrackNamespace{})
      .Append(quicr::Bytes{})
      .Append(quicr::messages::Location{})
      .Append(quicr::messages::Location{})
      .Append(quicr::messages::Parameters{}.Add(quicr::messages::ParameterType::kSubscriberPriority, 0));
    {
        std::lock_guard lock(request_stream->rx_mutex);
        request_stream->rx_data.Push(std::span<const uint8_t>(*request.ToBytes()));
    }

    connection->OnRecvStream(request_stream);
    session->BindFetchTrack({ connection->GetID(), 0 }, handler);
    REQUIRE(handler->IsRegistered());

    connection->SetStatus(quicr::Connection::Status::kDisconnected);

    CHECK(handler->GetStatus() == quicr::PublishTrackHandler::Status::kNotConnected);
    CHECK_FALSE(handler->IsRegistered());
    CHECK(handler->PublishObject({}, {}) == Status::kInternalError);
}

TEST_CASE("Unbinding one of several publishers keeps the subscriber request open")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestServerSession(transport, std::make_shared<AcceptSubscribeCallbacks>());
    const auto connection = session->GetDefaultConnection();
    const auto request_stream = std::make_shared<TestStream>(0, connection);
    auto request =
      quicr::messages::Message{}.PrependType(quicr::messages::ControlMessageType::kSubscribe).ReserveLength();
    request.Append(quicr::UintVar(0))
      .Append(quicr::TrackNamespace{})
      .Append(quicr::Bytes{})
      .Append(quicr::messages::Parameters{});
    {
        std::lock_guard lock(request_stream->rx_mutex);
        request_stream->rx_data.Push(std::span<const uint8_t>(*request.ToBytes()));
    }
    connection->OnRecvStream(request_stream);

    auto first = std::make_shared<TestStreamPublishTrackHandler>();
    auto second = std::make_shared<TestStreamPublishTrackHandler>();
    const quicr::RequestInfo request_info{ connection->GetID(), 0 };
    session->BindPublisherTrack(request_info, first);
    session->BindPublisherTrack(request_info, second);

    session->UnbindPublisherTrack(connection->GetID(), first, true);

    CHECK_FALSE(transport->publish_done_closes_stream);
    CHECK(second->CanPublish());

    session->UnbindPublisherTrack(connection->GetID(), second, true);
    CHECK(transport->publish_done_closes_stream);
}

TEST_CASE("PUBLISH_DONE follows the reset of every unfinished subgroup stream")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();

    session->PublishTrack(handler);

    // As PUBLISH_OK would.
    handler->SetStatus(quicr::PublishTrackHandler::Status::kOk);

    // Two groups, so two subgroup streams the application leaves open.
    quicr::ObjectHeaders headers{};
    const quicr::Bytes payload{ 1 };
    headers.payload_length = payload.size();
    REQUIRE(handler->PublishObject(headers, payload) == quicr::PublishTrackHandler::PublishObjectStatus::kOk);
    const auto first_stream_id = transport->last_data_stream->GetStreamId();
    headers.group_id = 1;
    REQUIRE(handler->PublishObject(headers, payload) == quicr::PublishTrackHandler::PublishObjectStatus::kOk);
    const auto second_stream_id = transport->last_data_stream->GetStreamId();
    REQUIRE(transport->created_streams == 2);

    session->UnpublishTrack(handler);

    REQUIRE(transport->reset_streams_at_publish_done.has_value());
    CHECK_EQ(*transport->reset_streams_at_publish_done, std::vector{ first_stream_id, second_stream_id });
    CHECK(transport->publish_done_closes_stream);
}

TEST_CASE("Paused publication ends with PUBLISH_DONE and FIN")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();

    session->PublishTrack(handler);
    handler->SetStatus(quicr::PublishTrackHandler::Status::kPaused);
    session->UnpublishTrack(handler);

    CHECK(transport->reset_streams_at_publish_done.has_value());
    CHECK(transport->publish_done_closes_stream);
}

TEST_CASE("Cancelled publication resets its streams without PUBLISH_DONE")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = std::make_shared<TestStreamPublishTrackHandler>();

    session->PublishTrack(handler);

    // As PUBLISH_OK would.
    handler->SetStatus(quicr::PublishTrackHandler::Status::kOk);

    quicr::ObjectHeaders headers{};
    const quicr::Bytes payload{ 1 };
    headers.payload_length = payload.size();
    REQUIRE(handler->PublishObject(headers, payload) == quicr::PublishTrackHandler::PublishObjectStatus::kOk);
    const auto data_stream_id = transport->last_data_stream->GetStreamId();

    session->UnpublishTrack(handler, false);

    CHECK_EQ(transport->reset_streams, std::vector{ data_stream_id });
    CHECK_FALSE(transport->reset_streams_at_publish_done.has_value());
    REQUIRE(transport->closed_stream != nullptr);
    CHECK_EQ(transport->closed_stream->GetStreamId(), 0);
    CHECK(transport->close_operation == quicr::StreamOperation::kCancel);
    CHECK(handler->GetStatus() == quicr::PublishTrackHandler::Status::kNotAnnounced);
}

TEST_CASE("Inbound fetch closure before binding removes the request")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto handler = quicr::PublishFetchHandler::Create({ {}, {} }, 0, quicr::messages::GroupOrder::kAscending, 1000);
    const auto request_stream = std::make_shared<TestStream>(0, session->GetDefaultConnection());
    auto request = quicr::messages::Message{}.PrependType(quicr::messages::ControlMessageType::kFetch).ReserveLength();
    request.Append(quicr::UintVar(0))
      .Append(quicr::messages::FetchType::kStandalone)
      .Append(quicr::TrackNamespace{})
      .Append(quicr::Bytes{})
      .Append(quicr::messages::Location{})
      .Append(quicr::messages::Location{})
      .Append(quicr::messages::Parameters{}.Add(quicr::messages::ParameterType::kSubscriberPriority, 0));
    {
        std::lock_guard lock(request_stream->rx_mutex);
        request_stream->rx_data.Push(std::span<const uint8_t>(*request.ToBytes()));
    }

    session->GetDefaultConnection()->OnRecvStream(request_stream);
    session->GetDefaultConnection()->OnStreamClosed(request_stream, quicr::StreamClosedFlag::kReset);
    session->BindFetchTrack({ session->GetDefaultConnection()->GetID(), 0 }, handler);

    CHECK_FALSE(handler->IsRegistered());
}

TEST_CASE("Inbound fetch handlers with identical request IDs remain scoped to their connections")
{
    auto transport = std::make_shared<TestTransport>();
    auto session = CreateTestSession(transport);
    auto second_connection = std::make_shared<TestConnection>(2);
    second_connection->SetDelegate(session);

    const auto receive_fetch = [](const std::shared_ptr<TestConnection>& connection) {
        const auto request_stream = std::make_shared<TestStream>(0, connection);
        auto request =
          quicr::messages::Message{}.PrependType(quicr::messages::ControlMessageType::kFetch).ReserveLength();
        request.Append(quicr::UintVar(0))
          .Append(quicr::messages::FetchType::kStandalone)
          .Append(quicr::TrackNamespace{})
          .Append(quicr::Bytes{})
          .Append(quicr::messages::Location{})
          .Append(quicr::messages::Location{})
          .Append(quicr::messages::Parameters{}.Add(quicr::messages::ParameterType::kSubscriberPriority, 0));
        {
            std::lock_guard lock(request_stream->rx_mutex);
            request_stream->rx_data.Push(std::span<const uint8_t>(*request.ToBytes()));
        }
        connection->OnRecvStream(request_stream);
        return request_stream;
    };

    const auto first_connection = std::static_pointer_cast<TestConnection>(session->GetDefaultConnection());
    const auto first_stream = receive_fetch(first_connection);
    auto first_handler =
      quicr::PublishFetchHandler::Create({ {}, {} }, 0, quicr::messages::GroupOrder::kAscending, 1000);
    session->BindFetchTrack({ first_connection->GetID(), 0 }, first_handler);
    REQUIRE(first_handler->IsRegistered());

    const auto second_stream = receive_fetch(second_connection);
    auto second_handler =
      quicr::PublishFetchHandler::Create({ {}, {} }, 0, quicr::messages::GroupOrder::kAscending, 1000);
    session->BindFetchTrack({ second_connection->GetID(), 0 }, second_handler);
    REQUIRE(second_handler->IsRegistered());

    first_connection->OnStreamClosed(first_stream, quicr::StreamClosedFlag::kReset);
    CHECK(first_handler->GetStatus() == quicr::PublishTrackHandler::Status::kUnsubscribed);
    CHECK(second_handler->IsRegistered());
    CHECK(second_handler->PublishObject({}, {}) == quicr::PublishTrackHandler::PublishObjectStatus::kOk);

    second_connection->OnStreamClosed(second_stream, quicr::StreamClosedFlag::kReset);
    CHECK(second_handler->GetStatus() == quicr::PublishTrackHandler::Status::kUnsubscribed);
}

TEST_CASE("Deferred PUBLISH acceptance does not restore a closed request")
{
    auto transport = std::make_shared<TestTransport>();
    auto callbacks = std::make_shared<DeferredPublishCallbacks>();
    auto session = CreateTestSession(transport, callbacks);
    auto handler = quicr::SubscribeTrackHandler::Create({ {}, {} }, 0, std::nullopt);
    const auto request_stream = std::make_shared<TestStream>(0, session->GetDefaultConnection());
    auto request =
      quicr::messages::Message{}.PrependType(quicr::messages::ControlMessageType::kPublish).ReserveLength();
    request.Append(quicr::UintVar(0))
      .Append(quicr::TrackNamespace{})
      .Append(quicr::Bytes{})
      .Append(quicr::UintVar(0))
      .Append(quicr::messages::Parameters{})
      .Append(quicr::messages::TrackExtensions{});
    {
        std::lock_guard lock(request_stream->rx_mutex);
        request_stream->rx_data.Push(std::span<const uint8_t>(*request.ToBytes()));
    }

    session->GetDefaultConnection()->OnRecvStream(request_stream);
    REQUIRE(callbacks->publish_completion);

    session->GetDefaultConnection()->OnStreamClosed(request_stream, quicr::StreamClosedFlag::kReset);
    session->BindSubscriberTrack(*callbacks->publish_request, *callbacks->publish_attributes, handler);
    callbacks->publish_completion(quicr::PublishResponse{});
    transport->RunDeferredReplies();

    CHECK_FALSE(handler->IsRegistered());
}

TEST_CASE("A PUBLISH handler bound in its callback can request a new group")
{
    auto transport = std::make_shared<TestTransport>();
    auto callbacks = std::make_shared<BindingPublishCallbacks>();
    auto session = CreateTestSession(transport, callbacks);
    const auto request_stream = std::make_shared<TestStream>(0, session->GetDefaultConnection());
    auto request =
      quicr::messages::Message{}.PrependType(quicr::messages::ControlMessageType::kPublish).ReserveLength();
    request.Append(quicr::UintVar(0))
      .Append(quicr::TrackNamespace{})
      .Append(quicr::Bytes{})
      .Append(quicr::UintVar(0))
      .Append(quicr::messages::Parameters{})
      .Append(quicr::messages::TrackExtensions{}.Add(quicr::messages::ExtensionType::kDynamicGroups, true));
    {
        std::lock_guard lock(request_stream->rx_mutex);
        request_stream->rx_data.Push(std::span<const uint8_t>(*request.ToBytes()));
    }

    session->GetDefaultConnection()->OnRecvStream(request_stream);

    CHECK(callbacks->handler->IsRegistered());
    REQUIRE(callbacks->bound_request_id.has_value());
    CHECK_EQ(*callbacks->bound_request_id, 0);
    CHECK(callbacks->new_group_requested);
}
