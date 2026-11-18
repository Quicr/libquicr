// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/handlers/fetch_track_handler.h"
#include "quicr/handlers/publish_fetch_handler.h"
#include "quicr/handlers/publish_namespace_handler.h"
#include "quicr/handlers/subscribe_namespace_handler.h"
#include "quicr/handlers/track_status_handler.h"
#include "quicr/session_callbacks.h"
#include "stream.h"

#include <doctest/doctest.h>

#include <deque>

namespace {
    using namespace quicr;
    using namespace quicr::messages;

    class MockConnection : public Connection
    {
      public:
        MockConnection()
          : Connection(1)
        {
        }
    };

    class MockStream : public Stream
    {
      public:
        MockStream(uint64_t id, const std::shared_ptr<Connection>& connection)
          : Stream(id, connection)
        {
        }
    };

    class RecordingTransport : public Transport
    {
      public:
        struct Send
        {
            std::shared_ptr<Stream> stream;
            Bytes bytes;
            bool fin;
            std::size_t prior_closes;
        };
        std::vector<Send> sends;
        std::vector<std::pair<uint64_t, StreamOperation>> closes;
        std::map<uint64_t, std::shared_ptr<Stream>> streams;
        std::deque<std::function<void()>> replies;
        uint64_t next_request = 0;
        uint64_t next_data = 2;

        TransportStatus Status() const override { return TransportStatus::kReady; }
        std::shared_ptr<Connection> Start() override { return nullptr; }
        std::shared_ptr<Connection> Connect(const TransportRemote&) override { return nullptr; }
        void Close(const std::shared_ptr<Connection>&, AppReasonForClose) override {}
        void CloseStream(const std::shared_ptr<Stream>& stream, StreamOperation op) override
        {
            if (stream) {
                closes.emplace_back(stream->GetStreamId(), op);
            }
        }
        bool Enqueue(const std::shared_ptr<Connection>&,
                     const std::shared_ptr<Stream>& stream,
                     std::shared_ptr<const Bytes> bytes,
                     uint8_t,
                     uint32_t,
                     EnqueueFlags flags) override
        {
            sends.push_back({ stream, bytes ? *bytes : Bytes{}, flags.close_stream, closes.size() });
            return true;
        }
        void EnqueueDatagram(const std::shared_ptr<Connection>&,
                             std::shared_ptr<const Bytes>,
                             uint8_t,
                             uint32_t) override
        {
        }
        std::shared_ptr<const Bytes> Dequeue(const std::shared_ptr<Connection>&) override { return nullptr; }
        int CloseWebTransportSession(const std::shared_ptr<Connection>&, uint32_t, const char*) override { return 0; }
        int DrainWebTransportSession(const std::shared_ptr<Connection>&) override { return 0; }
        std::shared_ptr<Stream> Make(uint64_t id, const std::shared_ptr<Connection>& connection)
        {
            auto [it, inserted] = streams.try_emplace(id);
            if (inserted) {
                it->second = std::make_shared<MockStream>(id, connection);
            }
            return it->second;
        }
        std::shared_ptr<Stream> CreateRequestStream(const std::shared_ptr<Connection>& c) override
        {
            const auto id = next_request;
            next_request += 4;
            return Make(id, c);
        }
        std::shared_ptr<Stream> CreateDataStream(const std::shared_ptr<Connection>& c,
                                                 uint8_t,
                                                 std::shared_ptr<QuicStreamTxMetrics>) override
        {
            const auto id = next_data;
            next_data += 4;
            return Make(id, c);
        }
        std::shared_ptr<Stream> CreateControlStream(const std::shared_ptr<Connection>& c) override
        {
            return CreateDataStream(c, 0, nullptr);
        }
        bool Closed(uint64_t id, StreamOperation op) const
        {
            return std::find(closes.begin(), closes.end(), std::pair{ id, op }) != closes.end();
        }
        bool SentStopSending(uint64_t id) const
        {
            return Closed(id, StreamOperation::kStopSending) || Closed(id, StreamOperation::kCancel);
        }
        bool Finished(uint64_t id) const
        {
            return Closed(id, StreamOperation::kFin) || std::ranges::any_of(sends, [id](const Send& send) {
                       return send.fin && send.stream->GetStreamId() == id;
                   });
        }
        void RunReplies()
        {
            while (!replies.empty()) {
                auto f = std::move(replies.front());
                replies.pop_front();
                f();
            }
        }

      private:
        void QueueDeferredReply(std::function<void()>&& reply) override { replies.push_back(std::move(reply)); }
    };

    const FullTrackName kTrack{ TrackNamespace({ "lifecycle" }), { 1 } };
    const Bytes kPayload{ 0x42 };
    const ObjectHeaders kObject{ .group_id = 0, .object_id = 0, .subgroup_id = 0, .payload_length = 1 };

    class Receiver : public SubscribeTrackHandler
    {
      public:
        Receiver()
          : SubscribeTrackHandler(kTrack, 0, GroupOrder::kAscending, std::monostate{})
        {
        }
    };

    class RejectingUpdatePublisher : public PublishTrackHandler
    {
      public:
        RejectingUpdatePublisher()
          : PublishTrackHandler(kTrack, TrackMode::kStream, 0, 0, 1000)
        {
        }

        Reply<Parameters, ErrorCode> RequestUpdateReceived(const Parameters&) override
        {
            return Unexpected<Error<ErrorCode>>(ErrorCode::kUnauthorized, std::nullopt);
        }
    };

    class NamespaceReceiver : public SubscribeNamespaceHandler
    {
      public:
        NamespaceReceiver()
          : SubscribeNamespaceHandler(kTrack.name_space, Mode::kNamespaces)
        {
        }

        void NamespaceReceived(const TrackNamespace& suffix) override { active.push_back(suffix); }
        void NamespaceDoneReceived(const TrackNamespace& suffix) override { done.push_back(suffix); }

        std::vector<TrackNamespace> active;
        std::vector<TrackNamespace> done;
    };

    class PublishingClient : public Session::ClientCallbacks
    {
      public:
        std::shared_ptr<PublishTrackHandler> publisher = std::make_shared<RejectingUpdatePublisher>();

        Reply<SubscribeResponse, RequestErrorCode> SubscribeReceived(const std::shared_ptr<Session>& session,
                                                                     const RequestInfo& request,
                                                                     const FullTrackName&,
                                                                     const SubscribeAttributes&) override
        {
            session->BindPublisherTrack(request, publisher, false);
            return SubscribeResponse{};
        }
    };

    class ServerCallbacks : public Session::ServerCallbacks
    {
      public:
        bool reject = false;
        bool defer = false;
        Reply<SubscribeResponse, RequestErrorCode>::CompletionType subscribe_reply;
        Reply<const FetchResponse, FetchErrorCode>::CompletionType fetch_reply;
        Reply<const PublishResponse, PublishErrorCode>::CompletionType publish_reply;
        Reply<TrackStatusResponse, RequestErrorCode>::CompletionType status_reply;
        Reply<std::vector<TrackNamespace>, RequestErrorCode>::CompletionType namespace_reply;
        Reply<void, RequestErrorCode>::CompletionType tracks_reply;
        Reply<void, PublishNamespaceErrorCode>::CompletionType publish_namespace_reply;
        std::optional<RequestInfo> deferred_request;
        std::optional<PublishAttributes> deferred_attributes;
        std::shared_ptr<PublishTrackHandler> publisher;
        std::shared_ptr<PublishFetchHandler> fetch;
        std::shared_ptr<SubscribeTrackHandler> receiver;
        Location fetch_end{ 1, 1 };
        unsigned cancellations = 0;
        unsigned fetch_cancellations = 0;
        Reply<SubscribeResponse, RequestErrorCode> SubscribeReceived(const std::shared_ptr<Session>& session,
                                                                     const RequestInfo& request,
                                                                     const FullTrackName&,
                                                                     const SubscribeAttributes&) override
        {
            if (reject) {
                return Unexpected<Error<RequestErrorCode>>(RequestErrorCode::kUnauthorized, std::nullopt);
            }
            if (defer) {
                deferred_request = request;
                return Reply<SubscribeResponse, RequestErrorCode>::Defer(
                  [this](auto&& done) { subscribe_reply = std::move(done); });
            }
            publisher = PublishTrackHandler::Create(kTrack, TrackMode::kStream, 0, 0, 1000, { 0, 0 });
            session->BindPublisherTrack(request, publisher, false);
            return SubscribeResponse{};
        }
        Reply<const PublishResponse, PublishErrorCode> PublishReceived(
          const std::shared_ptr<Session>& session,
          const RequestInfo& request,
          const PublishAttributes& attributes,
          std::weak_ptr<SubscribeNamespaceHandler>) override
        {
            if (reject) {
                return Unexpected<Error<PublishErrorCode>>(PublishErrorCode::kRejected, std::nullopt);
            }
            if (defer) {
                deferred_request = request;
                deferred_attributes.emplace(attributes);
                return Reply<const PublishResponse, PublishErrorCode>::Defer(
                  [this](auto&& done) { publish_reply = std::move(done); });
            }
            receiver = std::make_shared<Receiver>();
            session->BindSubscriberTrack(request, attributes, receiver);
            return PublishResponse{};
        }
        Reply<const FetchResponse, FetchErrorCode> StandaloneFetchReceived(const std::shared_ptr<Session>& session,
                                                                           const RequestInfo& request,
                                                                           const FullTrackName&,
                                                                           const StandaloneFetchAttributes&) override
        {
            if (reject) {
                return Unexpected<Error<FetchErrorCode>>(FetchErrorCode::kInvalidRange, std::nullopt);
            }
            if (defer) {
                deferred_request = request;
                return Reply<const FetchResponse, FetchErrorCode>::Defer(
                  [this](auto&& done) { fetch_reply = std::move(done); });
            }
            fetch = PublishFetchHandler::Create(kTrack, 0, GroupOrder::kAscending, 1000);
            session->BindFetchTrack(request, fetch);
            return FetchResponse{ .largest_location = fetch_end };
        }
        Reply<std::vector<TrackNamespace>, RequestErrorCode> SubscribeNamespaceReceived(
          const std::shared_ptr<Session>&,
          const TrackNamespace&,
          const SubscribeNamespaceAttributes&) override
        {
            if (reject) {
                return Unexpected<Error<RequestErrorCode>>(RequestErrorCode::kUnauthorized, std::nullopt);
            }
            if (defer) {
                return Reply<std::vector<TrackNamespace>, RequestErrorCode>::Defer(
                  [this](auto&& done) { namespace_reply = std::move(done); });
            }
            return std::vector<TrackNamespace>{};
        }
        Reply<void, PublishNamespaceErrorCode> PublishNamespaceReceived(const std::shared_ptr<Session>&,
                                                                        const TrackNamespace&,
                                                                        const PublishNamespaceAttributes&) override
        {
            if (reject) {
                return Unexpected<Error<PublishNamespaceErrorCode>>(PublishNamespaceErrorCode::kInternalError,
                                                                    std::nullopt);
            }
            if (defer) {
                return Reply<void, PublishNamespaceErrorCode>::Defer(
                  [this](auto&& done) { publish_namespace_reply = std::move(done); });
            }
            return {};
        }
        Reply<void, RequestErrorCode> SubscribeTracksReceived(const std::shared_ptr<Session>&,
                                                              const TrackNamespace&,
                                                              const SubscribeNamespaceAttributes&) override
        {
            if (reject) {
                return Unexpected<Error<RequestErrorCode>>(RequestErrorCode::kUnauthorized, std::nullopt);
            }
            if (defer) {
                return Reply<void, RequestErrorCode>::Defer([this](auto&& done) { tracks_reply = std::move(done); });
            }
            return {};
        }
        Reply<TrackStatusResponse, RequestErrorCode> TrackStatusReceived(const std::shared_ptr<Session>&,
                                                                         const FullTrackName&) override
        {
            if (defer) {
                return Reply<TrackStatusResponse, RequestErrorCode>::Defer(
                  [this](auto&& done) { status_reply = std::move(done); });
            }
            return Unexpected<Error<RequestErrorCode>>(RequestErrorCode::kUnauthorized, std::nullopt);
        }
        void FetchCancelReceived(const std::shared_ptr<Session>&, const RequestInfo&) override
        {
            ++fetch_cancellations;
        }
        void UnsubscribeReceived(const std::shared_ptr<Session>&, const RequestInfo&) override { ++cancellations; }
    };

    struct Endpoint
    {
        std::shared_ptr<RecordingTransport> transport = std::make_shared<RecordingTransport>();
        std::shared_ptr<MockConnection> connection = std::make_shared<MockConnection>();
        std::shared_ptr<Session> session;
        explicit Endpoint(std::shared_ptr<Session::ClientCallbacks> callbacks = nullptr)
          : session(Session::Create(ClientConfig{}, transport, connection, std::move(callbacks), nullptr))
        {
            Connect();
        }
        explicit Endpoint(const std::shared_ptr<ServerCallbacks>& callbacks)
          : session(Session::Create(ServerConfig{}, transport, connection, callbacks, nullptr))
        {
            transport->next_request = 1;
            transport->next_data = 3;
            Connect();
        }
        void Connect()
        {
            connection->SetDelegate(session);
            connection->RecordSetupSent();
            connection->RecordSetupReceived();
        }
        void Receive(const RecordingTransport::Send& send)
        {
            auto stream = transport->Make(send.stream->GetStreamId(), connection);
            if (!send.bytes.empty()) {
                {
                    std::lock_guard lock(stream->rx_mutex);
                    stream->rx_data.Push(send.bytes);
                }
                connection->OnRecvStream(stream);
            }
            if (send.fin) {
                connection->OnStreamClosed(stream, StreamClosedFlag::kFin);
            }
        }
        // Deliver the operation requested by the peer Session as directional transport events.
        void ReceiveClose(const std::pair<uint64_t, StreamOperation>& close)
        {
            const auto [id, operation] = close;
            switch (operation) {
                case StreamOperation::kCancel:
                    PeerClose(id, StreamClosedFlag::kStopSending);
                    PeerClose(id, StreamClosedFlag::kReset);
                    break;
                case StreamOperation::kReset:
                    PeerClose(id, StreamClosedFlag::kReset);
                    break;
                case StreamOperation::kStopSending:
                    PeerClose(id, StreamClosedFlag::kStopSending);
                    break;
                case StreamOperation::kFin:
                    PeerClose(id, StreamClosedFlag::kFin);
                    break;
            }
        }
        void PeerClose(uint64_t id, StreamClosedFlag flag)
        {
            connection->OnStreamClosed(transport->Make(id, connection), flag);
        }
    };

    BytesSpan CheckMessage(const RecordingTransport::Send& send, ControlMessageType type, uint64_t id, bool fin)
    {
        CHECK(send.stream->GetStreamId() == id);
        CHECK(send.fin == fin);
        BytesSpan bytes(send.bytes);
        REQUIRE_FALSE(bytes.empty());
        CHECK(Message::ParseField<uint64_t>(bytes) == static_cast<uint64_t>(type));
        std::uint16_t length{};
        REQUIRE(bytes.size() >= sizeof(length));
        bytes = bytes >> length;
        CHECK(bytes.size() == length);
        return bytes;
    }

    struct RequestEndpoints
    {
        Endpoint client;
        std::shared_ptr<ServerCallbacks> callbacks = std::make_shared<ServerCallbacks>();
        Endpoint server{ callbacks };

        uint64_t Open(ControlMessageType type, bool fin = false)
        {
            REQUIRE(client.transport->sends.size() == 1);
            const auto& request = client.transport->sends.front();
            const auto id = request.stream->GetStreamId();
            CHECK(request.stream->IsBidirectional());
            CheckMessage(request, type, id, fin);
            server.Receive(request);
            return id;
        }

        void Accept(uint64_t id, ControlMessageType type, bool fin = false)
        {
            REQUIRE(server.transport->sends.size() == 1);
            const auto& response = server.transport->sends.front();
            CheckMessage(response, type, id, fin);
            client.Receive(response);
        }

        void Reject(uint64_t id, const auto& handler, ErrorCode error_code, bool requester_sent_fin = false)
        {
            // Section 3.3.2: REQUEST_ERROR is the only response and arrives before the responder's FIN.
            REQUIRE(server.transport->closes.empty());
            REQUIRE(server.transport->sends.size() == 1);
            const auto& response = server.transport->sends.front();
            auto bytes = CheckMessage(response, ControlMessageType::kRequestError, id, true);
            CHECK(Message::ParseField<ErrorCode>(bytes) == error_code);
            static_cast<void>(Message::ParseField<uint64_t>(bytes)); // Retry Interval.
            static_cast<void>(Message::ParseField<Bytes>(bytes));    // Error Reason.
            CHECK(bytes.empty());
            client.Receive(response);
            CHECK_FALSE(handler->GetRequestId());
            if (requester_sent_fin) {
                CHECK(client.transport->closes.empty());
            } else {
                REQUIRE(client.transport->closes.size() == 1);
                REQUIRE(client.transport->Closed(id, StreamOperation::kFin));
                server.ReceiveClose(client.transport->closes.front());
            }
            CHECK(handler.use_count() == 1);
        }

        void DeliverCancellation(uint64_t id)
        {
            REQUIRE(client.transport->closes.size() == 1);
            REQUIRE(client.transport->Closed(id, StreamOperation::kCancel));
            server.ReceiveClose(client.transport->closes.front());
            CHECK(server.transport->Closed(id, StreamOperation::kCancel));
        }
    };

    void CheckUpdateFailed(const Endpoint& publisher,
                           Endpoint& subscriber,
                           const std::shared_ptr<SubscribeTrackHandler>& receiver,
                           uint64_t request_id,
                           uint64_t subgroup_id,
                           std::size_t before)
    {
        // Draft-18 §§10.9.1 and 10.11. Both control messages use the existing request stream.
        const auto& sends = publisher.transport->sends;
        CHECK(sends.size() == before + 2);
        if (sends.size() <= before) {
            return;
        }
        CheckMessage(sends.at(before), ControlMessageType::kRequestError, request_id, false);
        if (sends.size() != before + 2) {
            return;
        }
        const auto& done = sends.back();
        auto bytes = CheckMessage(done, ControlMessageType::kPublishDone, request_id, true);
        CHECK(Message::ParseField<PublishDoneStatusCode>(bytes) == PublishDoneStatusCode::kUpdateFailed);
        CHECK(Message::ParseField<uint64_t>(bytes) == 1);
        REQUIRE(done.prior_closes == 1);
        CHECK(publisher.transport->closes.front() == std::pair{ subgroup_id, StreamOperation::kReset });
        subscriber.Receive(sends.at(before));
        subscriber.Receive(done);
        CHECK(receiver->GetPublishDoneStreamCount() == 1);
        CHECK_FALSE(receiver->GetRequestId());
    }

    // Sections 5.1.1, 10.11 and 11.4.3: finish one subgroup, reset the unfinished one,
    // then send PUBLISH_DONE with the total number opened and FIN the response direction.
    void CompleteSubscription(Endpoint& publisher,
                              Endpoint& subscriber,
                              const std::shared_ptr<PublishTrackHandler>& handler,
                              const std::shared_ptr<SubscribeTrackHandler>& receiver,
                              uint64_t id,
                              const auto& finish)
    {
        REQUIRE(handler->PublishObject(kObject, kPayload) == PublishTrackHandler::PublishObjectStatus::kOk);
        const auto complete = publisher.transport->sends.back().stream->GetStreamId();
        handler->EndSubgroup(kObject.group_id, kObject.subgroup_id);
        const auto& subgroup_fin = publisher.transport->sends.back();
        CHECK(subgroup_fin.stream->GetStreamId() == complete);
        CHECK(subgroup_fin.fin);

        auto next = kObject;
        ++next.group_id;
        REQUIRE(handler->PublishObject(next, kPayload) == PublishTrackHandler::PublishObjectStatus::kOk);
        const auto incomplete = publisher.transport->sends.back().stream->GetStreamId();
        REQUIRE(incomplete != complete);

        const auto before_done = publisher.transport->sends.size();
        finish();
        REQUIRE(publisher.transport->sends.size() == before_done + 1);
        const auto& done = publisher.transport->sends.back();
        CheckMessage(done, ControlMessageType::kPublishDone, id, true);
        REQUIRE(done.prior_closes == 1);
        CHECK(publisher.transport->closes.front() == std::pair{ incomplete, StreamOperation::kReset });
        subscriber.Receive(done);
        CHECK(receiver->GetPublishDoneStreamCount() == 2);
        REQUIRE(subscriber.transport->closes.size() == 1);
        REQUIRE(subscriber.transport->Closed(id, StreamOperation::kFin));
        publisher.ReceiveClose(subscriber.transport->closes.front());
    }
}

// Draft-18 §§3.3.2, 5.1.1, 10.7–10.9 and 10.11.
TEST_SUITE_BEGIN("Request lifecycle - SUBSCRIBE");

TEST_CASE("Request lifecycle - SUBSCRIBE")
{
    RequestEndpoints pair;
    auto subscriber = std::make_shared<Receiver>();
    SUBCASE("Rejected")
    {
        pair.callbacks->reject = true;
        pair.client.session->SubscribeTrack(subscriber);
        pair.Reject(pair.Open(ControlMessageType::kSubscribe), subscriber, ErrorCode::kUnauthorized);
    }
    SUBCASE("Cancelled before the reply")
    {
        pair.callbacks->defer = true;
        pair.client.session->SubscribeTrack(subscriber);
        const auto id = pair.Open(ControlMessageType::kSubscribe);
        REQUIRE(pair.callbacks->subscribe_reply);
        pair.client.session->UnsubscribeTrack(subscriber);
        CHECK_FALSE(subscriber->GetRequestId());
        pair.DeliverCancellation(id);

        // The responder binds in its deferred completion, racing the cancellation.
        REQUIRE(pair.callbacks->deferred_request);
        auto publisher = PublishTrackHandler::Create(kTrack, TrackMode::kStream, 0, 0, 1000, { 0, 0 });
        CHECK_THROWS_AS(pair.server.session->BindPublisherTrack(*pair.callbacks->deferred_request, publisher, false),
                        std::logic_error);
        std::exchange(pair.callbacks->subscribe_reply, {})(SubscribeResponse{});
        pair.server.transport->RunReplies();
        CHECK(publisher->PublishObject(kObject, kPayload) != PublishTrackHandler::PublishObjectStatus::kOk);
        CHECK(pair.server.transport->sends.empty());
        CHECK(publisher.use_count() == 1);
    }
    SUBCASE("Accepted")
    {
        pair.client.session->SubscribeTrack(subscriber);
        const auto id = pair.Open(ControlMessageType::kSubscribe);
        pair.Accept(id, ControlMessageType::kSubscribeOk);
        REQUIRE(pair.callbacks->publisher);

        SUBCASE("Publisher ends the subscription")
        {
            CompleteSubscription(pair.server, pair.client, pair.callbacks->publisher, subscriber, id, [&] {
                pair.server.session->UnbindPublisherTrack(
                  pair.server.connection->GetID(), pair.callbacks->publisher, true);
            });
        }
        SUBCASE("Subscriber cancels with open subgroups")
        {
            REQUIRE(pair.callbacks->publisher->PublishObject(kObject, kPayload) ==
                    PublishTrackHandler::PublishObjectStatus::kOk);
            const auto first = pair.server.transport->sends.back().stream->GetStreamId();
            auto next = kObject;
            ++next.group_id;
            REQUIRE(pair.callbacks->publisher->PublishObject(next, kPayload) ==
                    PublishTrackHandler::PublishObjectStatus::kOk);
            const auto second = pair.server.transport->sends.back().stream->GetStreamId();
            REQUIRE(first != second);

            SUBCASE("Active") {}
            SUBCASE("Paused after a successful update")
            {
                subscriber->Pause();
                REQUIRE(pair.client.transport->sends.size() == 2);
                CheckMessage(pair.client.transport->sends.back(), ControlMessageType::kRequestUpdate, id, false);
                pair.server.Receive(pair.client.transport->sends.back());
                REQUIRE(pair.server.transport->sends.back().stream->GetStreamId() == id);
                CheckMessage(pair.server.transport->sends.back(), ControlMessageType::kRequestOk, id, false);
                pair.client.Receive(pair.server.transport->sends.back());
            }

            const auto sends = pair.server.transport->sends.size();
            pair.client.session->UnsubscribeTrack(subscriber);
            CHECK_FALSE(subscriber->GetRequestId());
            CHECK_FALSE(subscriber->GetReceivedTrackAlias());
            pair.DeliverCancellation(id);
            CHECK(pair.server.transport->Closed(first, StreamOperation::kReset));
            CHECK(pair.server.transport->Closed(second, StreamOperation::kReset));
            CHECK(pair.server.transport->sends.size() == sends);
            CHECK(pair.callbacks->cancellations == 1);
            std::weak_ptr<TrackHandler> released = pair.callbacks->publisher;
            pair.callbacks->publisher.reset();
            CHECK(released.expired());
            CHECK_NOTHROW(pair.client.session->UnsubscribeTrack(subscriber));
            CHECK(pair.client.transport->closes.size() == 1);
        }
        SUBCASE("Subscriber sends only STOP_SENDING")
        {
            // Section 5.1 terminates a subscription with STOP_SENDING alone, which other peers may send.
            REQUIRE(pair.callbacks->publisher->PublishObject(kObject, kPayload) ==
                    PublishTrackHandler::PublishObjectStatus::kOk);
            const auto subgroup = pair.server.transport->sends.back().stream->GetStreamId();
            const auto sends = pair.server.transport->sends.size();
            pair.server.PeerClose(id, StreamClosedFlag::kStopSending);
            CHECK(pair.server.transport->Closed(id, StreamOperation::kCancel));
            CHECK(pair.server.transport->Closed(subgroup, StreamOperation::kReset));
            CHECK(pair.server.transport->sends.size() == sends);
            CHECK(pair.callbacks->cancellations == 1);
        }
    }
}

TEST_CASE("Request lifecycle - SUBSCRIBE - Failed update ends the subscription" * doctest::expected_failures(2))
{
    RequestEndpoints pair;
    auto subscriber = std::make_shared<Receiver>();
    // A subscriber can initiate SUBSCRIBE from the server side, too.
    auto callbacks = std::make_shared<PublishingClient>();
    Endpoint publisher(callbacks);
    pair.server.session->SubscribeTrack(subscriber);
    REQUIRE(pair.server.transport->sends.size() == 1);
    const auto id = pair.server.transport->sends.front().stream->GetStreamId();
    publisher.Receive(pair.server.transport->sends.front());
    REQUIRE(publisher.transport->sends.size() == 1);
    CheckMessage(publisher.transport->sends.front(), ControlMessageType::kSubscribeOk, id, false);
    pair.server.Receive(publisher.transport->sends.front());

    REQUIRE(callbacks->publisher->PublishObject(kObject, kPayload) == PublishTrackHandler::PublishObjectStatus::kOk);
    const auto subgroup = publisher.transport->sends.back().stream->GetStreamId();
    const auto before_update = publisher.transport->sends.size();
    subscriber->Pause();
    REQUIRE(pair.server.transport->sends.size() == 2);
    CheckMessage(pair.server.transport->sends.back(), ControlMessageType::kRequestUpdate, id, false);
    publisher.Receive(pair.server.transport->sends.back());
    CheckUpdateFailed(publisher, pair.server, subscriber, id, subgroup, before_update);
}

TEST_SUITE_END();

// Draft-18 §§3.3.2, 5.1, 10.10 and 10.11.
TEST_SUITE_BEGIN("Request lifecycle - PUBLISH");

TEST_CASE("Request lifecycle - PUBLISH")
{
    RequestEndpoints pair;
    auto publisher = std::make_shared<RejectingUpdatePublisher>();
    SUBCASE("Rejected")
    {
        pair.callbacks->reject = true;
        pair.client.session->PublishTrack(publisher);
        pair.Reject(pair.Open(ControlMessageType::kPublish), publisher, ErrorCode::kUninterested);
    }
    SUBCASE("Cancelled before the reply")
    {
        pair.callbacks->defer = true;
        pair.client.session->PublishTrack(publisher);
        const auto id = pair.Open(ControlMessageType::kPublish);
        REQUIRE(pair.callbacks->publish_reply);

        // Exercise abrupt cancellation under §3.3.2. UnpublishTrack currently sends no
        // terminal message or close before PUBLISH_OK, so drive the responder directly.
        pair.server.PeerClose(id, StreamClosedFlag::kReset);
        CHECK(pair.server.transport->Closed(id, StreamOperation::kCancel));

        // The responder binds in its deferred completion, racing the cancellation.
        REQUIRE(pair.callbacks->deferred_request);
        REQUIRE(pair.callbacks->deferred_attributes);
        auto receiver = std::make_shared<Receiver>();
        CHECK_NOTHROW(pair.server.session->BindSubscriberTrack(
          *pair.callbacks->deferred_request, *pair.callbacks->deferred_attributes, receiver));
        std::exchange(pair.callbacks->publish_reply, {})(PublishResponse{});
        pair.server.transport->RunReplies();
        CHECK(pair.server.transport->sends.empty());
        CHECK_FALSE(receiver->GetRequestId());
        CHECK(receiver.use_count() == 1);
    }
    SUBCASE("Accepted")
    {
        pair.client.session->PublishTrack(publisher);
        const auto id = pair.Open(ControlMessageType::kPublish);
        pair.Accept(id, ControlMessageType::kRequestOk);
        REQUIRE(pair.callbacks->receiver);

        SUBCASE("Publisher ends the subscription")
        {
            CompleteSubscription(pair.client, pair.server, publisher, pair.callbacks->receiver, id, [&] {
                pair.client.session->UnpublishTrack(publisher);
            });
        }
        SUBCASE("Subscriber cancels with an open subgroup")
        {
            REQUIRE(publisher->PublishObject(kObject, kPayload) == PublishTrackHandler::PublishObjectStatus::kOk);
            const auto data_id = pair.client.transport->sends.back().stream->GetStreamId();
            SUBCASE("RESET_STREAM and STOP_SENDING")
            {
                pair.server.session->UnsubscribeTrack(pair.callbacks->receiver);
                REQUIRE(pair.server.transport->closes.size() == 1);
                REQUIRE(pair.server.transport->Closed(id, StreamOperation::kCancel));
                CHECK_FALSE(pair.callbacks->receiver->GetRequestId());
                pair.client.ReceiveClose(pair.server.transport->closes.front());
            }
            SUBCASE("STOP_SENDING only")
            {
                // Section 5.1 terminates a subscription with STOP_SENDING alone, which other peers may send.
                pair.client.PeerClose(id, StreamClosedFlag::kStopSending);
            }
            CHECK(pair.client.transport->Closed(id, StreamOperation::kCancel));
            CHECK(pair.client.transport->Closed(data_id, StreamOperation::kReset));
            CHECK(publisher->PublishObject(kObject, kPayload) != PublishTrackHandler::PublishObjectStatus::kOk);
        }
    }
}

TEST_CASE("Request lifecycle - PUBLISH - Unpublish before PUBLISH_OK" * doctest::expected_failures(2))
{
    RequestEndpoints pair;
    auto publisher = std::make_shared<RejectingUpdatePublisher>();
    // Draft-18 §5.1, Pending (Publisher) to Terminated.
    pair.callbacks->defer = true;
    pair.client.session->PublishTrack(publisher);
    const auto id = pair.Open(ControlMessageType::kPublish);
    REQUIRE(pair.callbacks->publish_reply);
    pair.client.session->UnpublishTrack(publisher);

    CHECK_MESSAGE(pair.client.transport->sends.size() == 2, "Unpublish must send PUBLISH_DONE");
    CHECK_MESSAGE((pair.client.transport->sends.size() == 2 && pair.client.transport->sends.back().fin),
                  "Unpublish must also FIN the request stream");
    if (pair.client.transport->sends.size() == 2) {
        const auto& done = pair.client.transport->sends.back();
        auto bytes = CheckMessage(done, ControlMessageType::kPublishDone, id, true);
        static_cast<void>(Message::ParseField<PublishDoneStatusCode>(bytes));
        CHECK(Message::ParseField<uint64_t>(bytes) == 0);
        pair.server.Receive(done);
        std::exchange(pair.callbacks->publish_reply, {})(PublishResponse{});
        pair.server.transport->RunReplies();
        CHECK(pair.server.transport->sends.empty());
    }
}

TEST_CASE("Request lifecycle - PUBLISH - Failed update ends the subscription" * doctest::expected_failures(2))
{
    RequestEndpoints pair;
    auto publisher = std::make_shared<RejectingUpdatePublisher>();
    pair.client.session->PublishTrack(publisher);
    const auto id = pair.Open(ControlMessageType::kPublish);
    pair.Accept(id, ControlMessageType::kRequestOk);
    REQUIRE(pair.callbacks->receiver);

    REQUIRE(publisher->PublishObject(kObject, kPayload) == PublishTrackHandler::PublishObjectStatus::kOk);
    const auto subgroup = pair.client.transport->sends.back().stream->GetStreamId();
    const auto before_update = pair.client.transport->sends.size();
    pair.callbacks->receiver->Pause();
    REQUIRE(pair.server.transport->sends.size() == 2);
    CheckMessage(pair.server.transport->sends.back(), ControlMessageType::kRequestUpdate, id, false);
    pair.client.Receive(pair.server.transport->sends.back());
    CheckUpdateFailed(pair.client, pair.server, pair.callbacks->receiver, id, subgroup, before_update);
}

TEST_SUITE_END();

// Draft-18 §§3.3.2, 5.2, 10.12 and 10.13.
TEST_SUITE_BEGIN("Request lifecycle - FETCH");

TEST_CASE("Request lifecycle - FETCH")
{
    RequestEndpoints pair;
    auto fetch = FetchTrackHandler::Create(kTrack, 0, { 0, 0 }, { 1, 0 }, GroupOrder::kAscending);
    SUBCASE("Rejected")
    {
        pair.callbacks->reject = true;
        pair.client.session->FetchTrack(fetch);
        pair.Reject(pair.Open(ControlMessageType::kFetch), fetch, ErrorCode::kInvalidRange);
    }
    SUBCASE("Cancelled before the reply")
    {
        pair.callbacks->defer = true;
        pair.client.session->FetchTrack(fetch);
        const auto id = pair.Open(ControlMessageType::kFetch);
        REQUIRE(pair.callbacks->fetch_reply);
        // Exercise the responder with a peer STOP_SENDING on the request stream.
        pair.server.PeerClose(id, StreamClosedFlag::kStopSending);
        CHECK(pair.server.transport->Closed(id, StreamOperation::kCancel));

        // The responder binds in its deferred completion, racing the cancellation.
        REQUIRE(pair.callbacks->deferred_request);
        auto publisher = PublishFetchHandler::Create(kTrack, 0, GroupOrder::kAscending, 1000);
        CHECK_NOTHROW(pair.server.session->BindFetchTrack(*pair.callbacks->deferred_request, publisher));
        std::exchange(pair.callbacks->fetch_reply, {})(FetchResponse{ .largest_location = pair.callbacks->fetch_end });
        pair.server.transport->RunReplies();
        CHECK(publisher->PublishObject(kObject, kPayload) != PublishTrackHandler::PublishObjectStatus::kOk);
        CHECK(pair.server.transport->sends.empty());
        CHECK(publisher.use_count() == 1);
    }
    SUBCASE("Accepted")
    {
        pair.client.session->FetchTrack(fetch);
        const auto id = pair.Open(ControlMessageType::kFetch);
        pair.Accept(id, ControlMessageType::kFetchOk);
        REQUIRE(pair.callbacks->fetch);
        REQUIRE(pair.callbacks->fetch->PublishObject(kObject, kPayload) ==
                PublishTrackHandler::PublishObjectStatus::kOk);
        REQUIRE(pair.server.transport->sends.size() == 3);
        const auto& header = pair.server.transport->sends.at(1);
        const auto& object = pair.server.transport->sends.at(2);
        const auto data_id = header.stream->GetStreamId();
        CHECK_FALSE(header.stream->IsBidirectional());
        BytesSpan bytes(header.bytes);
        CHECK(Message::ParseField<uint64_t>(bytes) == static_cast<uint64_t>(FetchHeaderType::kFetchHeader));
        REQUIRE(fetch->GetRequestId().has_value());
        CHECK(Message::ParseField<uint64_t>(bytes) == *fetch->GetRequestId());
        CHECK(object.stream->GetStreamId() == data_id);
        CHECK_FALSE(object.fin);
        pair.client.Receive(header);
        pair.client.Receive(object);

        SUBCASE("Data stream finishes")
        {
            // Draft-18 §5.2 defines successful completion on the data stream.
            pair.server.session->UnbindFetchTrack(pair.callbacks->fetch);
            REQUIRE(pair.server.transport->sends.size() == 4);
            const auto& fin = pair.server.transport->sends.back();
            CHECK(fin.stream->GetStreamId() == data_id);
            CHECK(fin.fin);
            pair.client.Receive(fin);
            CHECK(fetch->GetStatus() == FetchTrackHandler::Status::kDoneByFin);
        }
        SUBCASE("Requester sends STOP_SENDING after the data stream opens")
        {
            pair.server.PeerClose(id, StreamClosedFlag::kStopSending);
            REQUIRE(pair.server.transport->Closed(id, StreamOperation::kCancel));
            REQUIRE(pair.server.transport->Closed(data_id, StreamOperation::kReset));
            CHECK(pair.callbacks->fetch_cancellations == 1);
        }
        SUBCASE("Data stream is reset")
        {
            pair.server.PeerClose(id, StreamClosedFlag::kStopSending);
            REQUIRE(pair.server.transport->Closed(data_id, StreamOperation::kReset));
            pair.client.PeerClose(data_id, StreamClosedFlag::kReset);
            CHECK(fetch->GetStatus() == FetchTrackHandler::Status::kDoneByReset);
        }
    }
}

TEST_CASE("Request lifecycle - FETCH - Data stream FIN ends the request" * doctest::expected_failures(3))
{
    RequestEndpoints pair;
    auto fetch = FetchTrackHandler::Create(kTrack, 0, { 0, 0 }, { 1, 0 }, GroupOrder::kAscending);
    pair.client.session->FetchTrack(fetch);
    const auto id = pair.Open(ControlMessageType::kFetch);
    pair.Accept(id, ControlMessageType::kFetchOk);
    REQUIRE(pair.callbacks->fetch);
    REQUIRE(pair.callbacks->fetch->PublishObject(kObject, kPayload) == PublishTrackHandler::PublishObjectStatus::kOk);
    const auto data_id = pair.server.transport->sends.back().stream->GetStreamId();
    pair.server.session->UnbindFetchTrack(pair.callbacks->fetch);
    for (const auto& send : pair.server.transport->sends) {
        if (send.stream->GetStreamId() == data_id) {
            pair.client.Receive(send);
        }
    }
    REQUIRE(fetch->GetStatus() == FetchTrackHandler::Status::kDoneByFin);

    // Draft-18 §5.2: the requester's FETCH state ends with the data stream FIN, so it closes the request stream,
    // and the responder closes its direction too. The two streams' FINs are not ordered relative to each other.
    CHECK_FALSE(fetch->GetRequestId());
    CHECK(pair.client.transport->Finished(id));
    if (pair.client.transport->Finished(id)) {
        pair.server.PeerClose(id, StreamClosedFlag::kFin);
    }
    CHECK(pair.server.transport->Finished(id));
}

TEST_CASE("Request lifecycle - FETCH - Empty successful range finishes the data stream" * doctest::expected_failures(2))
{
    RequestEndpoints pair;
    // Object {0, 1} is a hole in a track with a later object at {1, 0}.
    // The FETCH_OK end is exclusive within the group.
    auto empty_fetch = FetchTrackHandler::Create(kTrack, 0, { 0, 1 }, { 0, 1 }, GroupOrder::kAscending);
    pair.callbacks->fetch_end = { 0, 2 };
    pair.client.session->FetchTrack(empty_fetch);
    const auto id = pair.Open(ControlMessageType::kFetch);
    pair.Accept(id, ControlMessageType::kFetchOk);
    REQUIRE(pair.callbacks->fetch);
    REQUIRE(empty_fetch->GetRequestId());
    pair.server.session->UnbindFetchTrack(pair.callbacks->fetch);

    // Draft-18 §10.12.3: an empty successful FETCH still has a data stream.
    CHECK(pair.server.transport->sends.size() >= 2);
    if (pair.server.transport->sends.size() >= 2) {
        const auto& header = pair.server.transport->sends.at(1);
        const auto data_id = header.stream->GetStreamId();
        CHECK_FALSE(header.stream->IsBidirectional());
        BytesSpan bytes(header.bytes);
        CHECK(Message::ParseField<uint64_t>(bytes) == static_cast<uint64_t>(FetchHeaderType::kFetchHeader));
        CHECK(Message::ParseField<uint64_t>(bytes) == *empty_fetch->GetRequestId());
        CHECK(bytes.empty());
        pair.client.Receive(header);
        for (std::size_t i = 2; i < pair.server.transport->sends.size(); ++i) {
            const auto& send = pair.server.transport->sends.at(i);
            CHECK(send.stream->GetStreamId() == data_id);
            CHECK(send.bytes.empty());
            pair.client.Receive(send);
        }
        if (pair.server.transport->Closed(data_id, StreamOperation::kFin)) {
            pair.client.PeerClose(data_id, StreamClosedFlag::kFin);
        }
    }
    CHECK(empty_fetch->GetStatus() == FetchTrackHandler::Status::kDoneByFin);
}

TEST_CASE("Request lifecycle - FETCH - Requester signals cancellation" * doctest::expected_failures(2))
{
    const auto sends_stop = [](bool defer) {
        RequestEndpoints pair;
        auto fetch = FetchTrackHandler::Create(kTrack, 0, { 0, 0 }, { 1, 0 }, GroupOrder::kAscending);
        pair.callbacks->defer = defer;
        pair.client.session->FetchTrack(fetch);
        const auto id = pair.Open(ControlMessageType::kFetch);
        if (defer) {
            REQUIRE(pair.callbacks->fetch_reply);
        } else {
            pair.Accept(id, ControlMessageType::kFetchOk);
            REQUIRE(pair.callbacks->fetch);
            REQUIRE(pair.callbacks->fetch->PublishObject(kObject, kPayload) ==
                    PublishTrackHandler::PublishObjectStatus::kOk);
            REQUIRE(pair.server.transport->sends.size() == 3);
            pair.client.Receive(pair.server.transport->sends.at(1));
            pair.client.Receive(pair.server.transport->sends.at(2));
        }

        pair.client.session->CancelFetchTrack(fetch);
        return pair.client.transport->SentStopSending(id);
    };
    const auto before_response = sends_stop(true);
    const auto after_data_stream_opened = sends_stop(false);
    CHECK(before_response);
    CHECK(after_data_stream_opened);
}

TEST_SUITE_END();

// Draft-18 §§3.3.2, 10.5 and 10.14.
TEST_SUITE_BEGIN("Request lifecycle - TRACK_STATUS");

TEST_CASE("Request lifecycle - TRACK_STATUS")
{
    RequestEndpoints pair;
    auto query = TrackStatusHandler::Create(kTrack);
    SUBCASE("Rejected")
    {
        pair.client.session->RequestTrackStatus(query);
        pair.Reject(pair.Open(ControlMessageType::kTrackStatus, true), query, ErrorCode::kUnauthorized, true);
        const auto error = query->GetError();
        REQUIRE(error);
        CHECK(error->reason_code == ErrorCode::kUnauthorized);
    }
    SUBCASE("Requester has already sent FIN")
    {
        pair.callbacks->defer = true;
        pair.client.session->RequestTrackStatus(query);
        const auto id = pair.Open(ControlMessageType::kTrackStatus, true);
        REQUIRE(pair.callbacks->status_reply);
        CHECK(pair.server.transport->sends.empty());
        CHECK(pair.server.transport->closes.empty());
        SUBCASE("Deferred reply completes")
        {
            std::exchange(pair.callbacks->status_reply, {})(TrackStatusResponse{});
            pair.server.transport->RunReplies();
            pair.Accept(id, ControlMessageType::kRequestOk, true);
            CHECK(query->GetResponse().has_value());
            CHECK_FALSE(query->GetRequestId());
            CHECK(pair.client.transport->closes.empty());
        }
        SUBCASE("STOP_SENDING cancels the remaining direction")
        {
            pair.client.session->CancelTrackStatus(query);
            CHECK_FALSE(query->GetRequestId());
            CHECK(query->GetStatus() == TrackStatusHandler::Status::kDoneByReset);
            REQUIRE(pair.client.transport->SentStopSending(id));
            pair.server.PeerClose(id, StreamClosedFlag::kStopSending);
            CHECK((pair.server.transport->Closed(id, StreamOperation::kReset) ||
                   pair.server.transport->Closed(id, StreamOperation::kCancel)));
            std::exchange(pair.callbacks->status_reply, {})(TrackStatusResponse{});
            pair.server.transport->RunReplies();
            CHECK(pair.server.transport->sends.empty());
        }
    }
}

TEST_SUITE_END();

// Draft-18 §§3.3.2, 6.2 and 10.15.
TEST_SUITE_BEGIN("Request lifecycle - PUBLISH_NAMESPACE");

TEST_CASE("Request lifecycle - PUBLISH_NAMESPACE")
{
    RequestEndpoints pair;
    auto publication = PublishNamespaceHandler::Create(kTrack.name_space);
    SUBCASE("Rejected")
    {
        pair.callbacks->reject = true;
        pair.client.session->PublishNamespace(publication);
        pair.Reject(pair.Open(ControlMessageType::kPublishNamespace), publication, ErrorCode::kInternalError);
    }
    SUBCASE("Withdrawn before the reply")
    {
        pair.callbacks->defer = true;
        pair.client.session->PublishNamespace(publication);
        const auto id = pair.Open(ControlMessageType::kPublishNamespace);
        REQUIRE(pair.callbacks->publish_namespace_reply);
        pair.client.session->PublishNamespaceDone(publication);
        pair.DeliverCancellation(id);
        std::exchange(pair.callbacks->publish_namespace_reply, {})({});
        pair.server.transport->RunReplies();
        CHECK(pair.server.transport->sends.empty());
    }
    SUBCASE("Accepted")
    {
        pair.client.session->PublishNamespace(publication);
        const auto id = pair.Open(ControlMessageType::kPublishNamespace);
        pair.Accept(id, ControlMessageType::kRequestOk);
        SUBCASE("Publisher withdraws")
        {
            pair.client.session->PublishNamespaceDone(publication);
            CHECK_FALSE(publication->GetRequestId());
            pair.DeliverCancellation(id);
            CHECK_NOTHROW(pair.client.session->PublishNamespaceDone(publication));
            CHECK(pair.client.transport->sends.size() == 1);
            CHECK(pair.server.transport->sends.size() == 1);
            CHECK(pair.client.transport->closes.size() == 1);
        }
        SUBCASE("Subscriber revokes acceptance")
        {
            pair.client.PeerClose(id, StreamClosedFlag::kStopSending);
            CHECK(pair.client.transport->Closed(id, StreamOperation::kCancel));
            CHECK(publication->GetStatus() == PublishNamespaceHandler::Status::kNotPublished);
            CHECK_FALSE(publication->GetRequestId());
        }
    }
}

TEST_SUITE_END();

// Draft-18 §§6.1 and 10.16–10.18.
TEST_SUITE_BEGIN("Request lifecycle - SUBSCRIBE_NAMESPACE");

TEST_CASE("Request lifecycle - SUBSCRIBE_NAMESPACE")
{
    RequestEndpoints pair;
    auto subscription = std::make_shared<NamespaceReceiver>();
    SUBCASE("Rejected")
    {
        pair.callbacks->reject = true;
        pair.client.session->SubscribeNamespace(subscription);
        pair.Reject(pair.Open(ControlMessageType::kSubscribeNamespace), subscription, ErrorCode::kUnauthorized);
    }
    SUBCASE("Cancelled before the reply")
    {
        pair.callbacks->defer = true;
        pair.client.session->SubscribeNamespace(subscription);
        const auto id = pair.Open(ControlMessageType::kSubscribeNamespace);
        REQUIRE(pair.callbacks->namespace_reply);
        pair.client.session->UnsubscribeNamespace(subscription);
        pair.DeliverCancellation(id);
        std::exchange(pair.callbacks->namespace_reply, {})(std::vector<TrackNamespace>{});
        pair.server.transport->RunReplies();
        CHECK(pair.server.transport->sends.empty());
    }
    SUBCASE("Accepted")
    {
        pair.client.session->SubscribeNamespace(subscription);
        const auto id = pair.Open(ControlMessageType::kSubscribeNamespace);
        pair.Accept(id, ControlMessageType::kRequestOk);
        const TrackNamespace child(std::vector<std::string>{ "lifecycle", "child" });
        pair.server.session->SendNamespace(child);
        REQUIRE(pair.server.transport->sends.size() == 2);
        CheckMessage(pair.server.transport->sends.at(1), ControlMessageType::kNamespace, id, false);
        pair.client.Receive(pair.server.transport->sends.at(1));
        REQUIRE(subscription->active == std::vector{ child.GetSuffix(1) });

        SUBCASE("Publisher withdraws one namespace")
        {
            pair.server.session->SendNamespaceDone(child);
            REQUIRE(pair.server.transport->sends.size() == 3);
            CheckMessage(pair.server.transport->sends.at(2), ControlMessageType::kNamespaceDone, id, false);
            pair.client.Receive(pair.server.transport->sends.at(2));
            CHECK(subscription->done == subscription->active);
        }
        SUBCASE("Requester cancels")
        {
            SUBCASE("FIN")
            {
                pair.server.PeerClose(id, StreamClosedFlag::kFin);
                CHECK(pair.server.transport->Closed(id, StreamOperation::kFin));
            }
            SUBCASE("RESET_STREAM")
            {
                pair.client.session->UnsubscribeNamespace(subscription);
                pair.DeliverCancellation(id);
            }

            pair.server.session->SendNamespace(child);
            CHECK(pair.server.transport->sends.size() == 2);
        }
    }
}

TEST_CASE("Request lifecycle - SUBSCRIBE_NAMESPACE - Response closure withdraws active namespaces" *
          doctest::expected_failures(2))
{
    // Draft-18 §10.18: the subscriber treats active namespaces as withdrawn.
    const auto withdraws = [](StreamClosedFlag flag) {
        RequestEndpoints pair;
        auto subscription = std::make_shared<NamespaceReceiver>();
        pair.client.session->SubscribeNamespace(subscription);
        const auto id = pair.Open(ControlMessageType::kSubscribeNamespace);
        pair.Accept(id, ControlMessageType::kRequestOk);

        const TrackNamespace child(std::vector<std::string>{ "lifecycle", "child" });
        pair.server.session->SendNamespace(child);
        REQUIRE(pair.server.transport->sends.size() == 2);
        CheckMessage(pair.server.transport->sends.back(), ControlMessageType::kNamespace, id, false);
        pair.client.Receive(pair.server.transport->sends.back());
        REQUIRE(subscription->active == std::vector{ child.GetSuffix(1) });

        pair.client.PeerClose(id, flag);
        return subscription->done == subscription->active;
    };
    const auto withdrawn_on_fin = withdraws(StreamClosedFlag::kFin);
    const auto withdrawn_on_reset = withdraws(StreamClosedFlag::kReset);
    CHECK(withdrawn_on_fin);
    CHECK(withdrawn_on_reset);
}

TEST_SUITE_END();

// Draft-18 §§6.1 and 10.19. Matching PUBLISH requests on separate streams are
// exercised by the Subscribe Tracks with matching track integration test.
TEST_SUITE_BEGIN("Request lifecycle - SUBSCRIBE_TRACKS");

TEST_CASE("Request lifecycle - SUBSCRIBE_TRACKS")
{
    RequestEndpoints pair;
    auto subscription = SubscribeNamespaceHandler::Create(kTrack.name_space, SubscribeNamespaceHandler::Mode::kTracks);
    SUBCASE("Rejected")
    {
        pair.callbacks->reject = true;
        pair.client.session->SubscribeNamespace(subscription);
        pair.Reject(pair.Open(ControlMessageType::kSubscribeTracks), subscription, ErrorCode::kUnauthorized);
    }
    SUBCASE("Cancelled before the reply")
    {
        pair.callbacks->defer = true;
        pair.client.session->SubscribeNamespace(subscription);
        const auto id = pair.Open(ControlMessageType::kSubscribeTracks);
        REQUIRE(pair.callbacks->tracks_reply);
        pair.client.session->UnsubscribeNamespace(subscription);
        pair.DeliverCancellation(id);
        std::exchange(pair.callbacks->tracks_reply, {})({});
        pair.server.transport->RunReplies();
        CHECK(pair.server.transport->sends.empty());
    }
    SUBCASE("Accepted")
    {
        pair.client.session->SubscribeNamespace(subscription);
        const auto id = pair.Open(ControlMessageType::kSubscribeTracks);
        pair.Accept(id, ControlMessageType::kRequestOk);

        SUBCASE("Requester cancels with FIN")
        {
            // Draft-18 §6.1 permits cancellation by FIN for namespace requests.
            pair.server.PeerClose(id, StreamClosedFlag::kFin);
            CHECK(pair.server.transport->Closed(id, StreamOperation::kFin));
        }
        SUBCASE("Requester cancels abruptly")
        {
            pair.client.session->UnsubscribeNamespace(subscription);
            pair.DeliverCancellation(id);
        }
    }
}

TEST_SUITE_END();
