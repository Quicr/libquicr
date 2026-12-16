// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "integration_test_support.h"
#include "test_server.h"

#include <quicr/quicr.h>

#include "quicr/handlers/subscribe_track_handler.h"
#include "quicr/session_manager.h"
#include "quicr/utilities/format.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

    std::chrono::milliseconds TestTimeout()
    {
        static const auto kTimeout = [] {
            constexpr std::uint32_t default_timeout_ms = 30'000;
            const char* const value = std::getenv("LIBQUICR_TEST_TIMEOUT_MS");
            if (value == nullptr) {
                return default_timeout_ms;
            }

            const std::string_view text(value);
            std::uint32_t parsed = 0;
            const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
            return result.ec == std::errc{} && result.ptr == text.data() + text.size() && parsed != 0
                     ? parsed
                     : default_timeout_ms;
        }();
        return std::chrono::milliseconds(kTimeout);
    }

    constexpr std::uint32_t kInactiveMetricsSampleMs = 3'600'000;
    constexpr std::array<std::uint8_t, 9> kPayload{ 'c', '-', 'a', 'p', 'i', '-', 'm', 'o', 'q' };

    class Event
    {
      public:
        void Signal()
        {
            {
                std::lock_guard lock(mutex_);
                ++signals_;
            }
            cv_.notify_one();
        }

        bool Wait()
        {
            std::unique_lock lock(mutex_);
            if (!cv_.wait_for(lock, TestTimeout(), [this] { return signals_ != 0; })) {
                return false;
            }
            --signals_;
            return true;
        }

      private:
        std::mutex mutex_;
        std::condition_variable cv_;
        std::size_t signals_{};
    };

    template<typename T, void (*Destroy)(T*)>
    using Handle = std::unique_ptr<T, decltype(Destroy)>;

    using Manager = Handle<quicr_session_manager_t, quicr_session_manager_destroy>;
    using Namespace = Handle<quicr_track_namespace_t, quicr_track_namespace_destroy>;
    using FullTrackName = Handle<quicr_full_track_name_t, quicr_full_track_name_destroy>;
    using PublishTrack = Handle<quicr_publish_track_handler_t, quicr_publish_track_handler_destroy>;
    using SubscribeTrack = Handle<quicr_subscribe_track_handler_t, quicr_subscribe_track_handler_destroy>;
    using FetchTrack = Handle<quicr_fetch_track_handler_t, quicr_fetch_track_handler_destroy>;
    using PublishNamespace = Handle<quicr_publish_namespace_handler_t, quicr_publish_namespace_handler_destroy>;
    using SubscribeNamespace = Handle<quicr_subscribe_namespace_handler_t, quicr_subscribe_namespace_handler_destroy>;
    using TrackStatus = Handle<quicr_track_status_track_handler_t, quicr_track_status_handler_destroy>;
    using PublishFetch = Handle<quicr_publish_fetch_handler_t, quicr_publish_fetch_handler_destroy>;

    struct RelayFixture
    {
        RelayFixture()
        {
            auto config = quicr_test::MakeTestServerConfig();
            config.transport_config.metrics_sample_ms = kInactiveMetricsSampleMs;
            config.transport_config.max_connections = 32;
            manager.AddTransport(config, server);
        }

        std::string ConnectUri() const
        {
            return quicr::format("moq://{}:{}/relay", quicr_test::kIp, quicr_test::GetTestPort());
        }

        std::shared_ptr<quicr_test::TestServer> server = quicr_test::TestServer::Create();
        quicr::SessionManager manager;
    };

    class ReadyClientCallbacks final : public quicr::Session::Callbacks
    {
      public:
        static std::shared_ptr<ReadyClientCallbacks> Create() { return std::make_shared<ReadyClientCallbacks>(); }

        std::future<void> Ready() { return ready_.get_future(); }

      private:
        void StatusChanged(const std::shared_ptr<quicr::Session>&, const quicr::Session::Status status) override
        {
            if (status == quicr::Session::Status::kReady && !signaled_.test_and_set()) {
                ready_.set_value();
            }
        }

        std::promise<void> ready_;
        std::atomic_flag signaled_ = ATOMIC_FLAG_INIT;
    };

    class JoiningSubscribeHandler final : public quicr::SubscribeTrackHandler
    {
      public:
        static std::shared_ptr<JoiningSubscribeHandler> Create(const quicr::FullTrackName& full_track_name)
        {
            const JoiningFetch joining_fetch{
                .priority = 0,
                .group_order = quicr::messages::GroupOrder::kAscending,
                .parameters = {},
                .joining_start = 0,
                .absolute = true,
            };
            return std::shared_ptr<JoiningSubscribeHandler>(
              new JoiningSubscribeHandler(full_track_name, joining_fetch));
        }

      private:
        JoiningSubscribeHandler(const quicr::FullTrackName& full_track_name, const JoiningFetch& joining_fetch)
          : SubscribeTrackHandler(full_track_name,
                                  0,
                                  quicr::messages::GroupOrder::kAscending,
                                  quicr::messages::SubscriptionFilter{},
                                  joining_fetch)
        {
        }
    };

    struct Names
    {
        explicit Names(const std::string_view track)
          : name_space(nullptr, quicr_track_namespace_destroy)
          , full_track_name(nullptr, quicr_full_track_name_destroy)
        {
            static constexpr std::array<std::uint8_t, 5> kNamespace{ 'c', '-', 'a', 'p', 'i' };
            const quicr_byte_span_t entry{ kNamespace.data(), kNamespace.size() };
            quicr_track_namespace_t* created_namespace = nullptr;
            REQUIRE(quicr_track_namespace_create(&entry, 1, &created_namespace) == QUICR_STATUS_OK);
            name_space.reset(created_namespace);

            const quicr_byte_span_t track_name{
                reinterpret_cast<const std::uint8_t*>(track.data()),
                track.size(),
            };
            quicr_full_track_name_t* created_name = nullptr;
            REQUIRE(quicr_full_track_name_create(name_space.get(), track_name, &created_name) == QUICR_STATUS_OK);
            full_track_name.reset(created_name);
        }

        Namespace name_space;
        FullTrackName full_track_name;
    };

    struct SessionContext
    {
        Event ready;
        Event metrics;
        Event removed;
        quicr_session_status_t status{ QUICR_SESSION_STATUS_NOT_CONNECTED };
        quicr_session_t* session{};
    };

    void AcceptSetup(quicr_session_t*, const quicr_setup_attributes_t*, quicr_reply_t* reply, void*)
    {
        CHECK(quicr_reply_accept(reply) == QUICR_STATUS_OK);
    }

    void SessionStatusChanged(quicr_session_t*, const quicr_session_status_t status, void* user_data)
    {
        auto& context = *static_cast<SessionContext*>(user_data);
        if (status == QUICR_SESSION_STATUS_READY || status == QUICR_SESSION_STATUS_INTERNAL_ERROR ||
            status == QUICR_SESSION_STATUS_INVALID_PARAMS || status == QUICR_SESSION_STATUS_FAILED_TO_CONNECT) {
            context.status = status;
            context.ready.Signal();
        }
    }

    void ConnectionMetricsSampled(quicr_session_t*, const quicr_connection_metrics_t* metrics, void* user_data)
    {
        if (metrics != nullptr) {
            static_cast<SessionContext*>(user_data)->metrics.Signal();
        }
    }

    void SessionRemoved(quicr_session_manager_t*, quicr_session_t* session, void* user_data)
    {
        auto& context = *static_cast<SessionContext*>(user_data);
        if (session == context.session) {
            context.removed.Signal();
        }
    }

    quicr_session_t* AddClient(quicr_session_manager_t* manager,
                               const std::string& uri,
                               const char* endpoint_id,
                               SessionContext& context,
                               const std::uint32_t metrics_sample_ms = kInactiveMetricsSampleMs)
    {
        quicr_client_config_t config;
        quicr_client_config_init(&config);
        config.endpoint_id = endpoint_id;
        config.connect_uri = uri.c_str();
        config.transport_config.metrics_sample_ms = metrics_sample_ms;
#ifndef QUICR_TEST_NO_CERT_VERIFIER
        config.transport_config.tls_root_trust_filename = "server-cert.pem";
#endif

        const quicr_session_callbacks_t callbacks{
            .user_data = &context,
            .setup_received = AcceptSetup,
            .status_changed = SessionStatusChanged,
            .metrics_sampled = metrics_sample_ms == kInactiveMetricsSampleMs ? nullptr : ConnectionMetricsSampled,
        };
        quicr_session_t* session = nullptr;
        REQUIRE(quicr_session_manager_add_client(manager, &config, &callbacks, &session) == QUICR_STATUS_OK);
        REQUIRE(session != nullptr);
        context.session = session;
        REQUIRE(context.ready.Wait());
        REQUIRE(context.status == QUICR_SESSION_STATUS_READY);
        return session;
    }

    struct TrackContext
    {
        Event ready;
        Event metrics;
        Event object;
        Event object_status;
        Event subgroup;
        Event datagram;
        Event forwarding_started;
        Event forwarding_data;
        std::array<std::uint8_t, 64> received{};
        std::size_t received_size{};
        std::uint64_t group_id{};
        std::uint64_t object_id{};
        quicr_object_status_t status{};
        quicr_publish_track_handler_status_t publish_status{ QUICR_PUBLISH_TRACK_HANDLER_STATUS_NOT_CONNECTED };
        quicr_subscribe_track_handler_status_t subscribe_status{ QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_NOT_CONNECTED };
    };

    void PublishStatusChanged(quicr_publish_track_handler_t*,
                              const quicr_publish_track_handler_status_t status,
                              void* user_data)
    {
        auto& context = *static_cast<TrackContext*>(user_data);
        if (status != QUICR_PUBLISH_TRACK_HANDLER_STATUS_PENDING_ANNOUNCE_RESPONSE &&
            status != QUICR_PUBLISH_TRACK_HANDLER_STATUS_PENDING_PUBLISH_OK &&
            status != QUICR_PUBLISH_TRACK_HANDLER_STATUS_SENDING_UNANNOUNCE &&
            status != QUICR_PUBLISH_TRACK_HANDLER_STATUS_SUBSCRIPTION_UPDATED &&
            status != QUICR_PUBLISH_TRACK_HANDLER_STATUS_NEW_GROUP_REQUESTED &&
            status != QUICR_PUBLISH_TRACK_HANDLER_STATUS_PAUSED) {
            context.publish_status = status;
            context.ready.Signal();
        }
    }

    void SubscribeStatusChanged(quicr_subscribe_track_handler_t*,
                                const quicr_subscribe_track_handler_status_t status,
                                void* user_data)
    {
        auto& context = *static_cast<TrackContext*>(user_data);
        if (status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_OK ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_NOT_CONNECTED ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_ERROR ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_NOT_AUTHORIZED ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_CANCELLED ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_DONE_BY_FIN ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_DONE_BY_RESET) {
            context.subscribe_status = status;
            context.ready.Signal();
        }
    }

    void PublishMetricsSampled(quicr_publish_track_handler_t*,
                               const quicr_publish_track_metrics_t* metrics,
                               void* user_data)
    {
        if (metrics != nullptr) {
            static_cast<TrackContext*>(user_data)->metrics.Signal();
        }
    }

    void SubscribeMetricsSampled(quicr_subscribe_track_handler_t*,
                                 const quicr_subscribe_track_metrics_t* metrics,
                                 void* user_data)
    {
        if (metrics != nullptr) {
            static_cast<TrackContext*>(user_data)->metrics.Signal();
        }
    }

    void ObjectReceived(const quicr_object_headers_t* headers,
                        const quicr_byte_span_t data,
                        const quicr_stream_header_properties_t*,
                        void* user_data)
    {
        auto& context = *static_cast<TrackContext*>(user_data);
        if (headers == nullptr || data.size > context.received.size()) {
            return;
        }
        std::copy_n(data.data, data.size, context.received.data());
        context.received_size = data.size;
        context.group_id = headers->group_id;
        context.object_id = headers->object_id;
        context.status = headers->status;
        context.object.Signal();
    }

    void ObjectStatusReceived(const quicr_object_headers_t* headers, void* user_data)
    {
        if (headers == nullptr) {
            return;
        }
        auto& context = *static_cast<TrackContext*>(user_data);
        context.group_id = headers->group_id;
        context.object_id = headers->object_id;
        context.status = headers->status;
        context.object_status.Signal();
    }

    void SubgroupEnded(const std::uint64_t, const std::uint64_t, const bool reset, void* user_data)
    {
        if (!reset) {
            static_cast<TrackContext*>(user_data)->subgroup.Signal();
        }
    }

    void DatagramReceived(const quicr_byte_span_t data, void* user_data)
    {
        if (data.size != 0) {
            static_cast<TrackContext*>(user_data)->datagram.Signal();
        }
    }

    void ForwardingStarted(const std::uint64_t,
                           const std::uint64_t,
                           const bool,
                           const std::uint8_t,
                           const quicr_stream_header_properties_t*,
                           void* user_data)
    {
        static_cast<TrackContext*>(user_data)->forwarding_started.Signal();
    }

    void ForwardingData(const std::uint64_t, const std::uint64_t, const quicr_byte_span_t data, void* user_data)
    {
        if (data.size != 0) {
            static_cast<TrackContext*>(user_data)->forwarding_data.Signal();
        }
    }

    enum class Delivery
    {
        kStream,
        kDatagram,
        kForwarding,
    };

    void RunPublishSubscribe(const Delivery delivery)
    {
        RelayFixture relay;
        const auto uri = relay.ConnectUri();
        SessionContext subscriber_session_context;
        SessionContext publisher_session_context;
        Manager manager(nullptr, quicr_session_manager_destroy);
        quicr_session_manager_t* created_manager = nullptr;
        REQUIRE(quicr_session_manager_create(nullptr, &created_manager) == QUICR_STATUS_OK);
        manager.reset(created_manager);

        const auto metrics_interval = delivery == Delivery::kStream ? 10U : kInactiveMetricsSampleMs;
        auto* subscriber_session =
          AddClient(manager.get(), uri, "c-api-subscriber", subscriber_session_context, metrics_interval);
        auto* publisher_session =
          AddClient(manager.get(), uri, "c-api-publisher", publisher_session_context, metrics_interval);
        Names names(delivery == Delivery::kStream     ? "stream"
                    : delivery == Delivery::kDatagram ? "datagram"
                                                      : "forwarding");

        TrackContext subscriber;
        const quicr_subscribe_track_handler_callbacks_t track_callbacks{
            .user_data = &subscriber,
            .status_changed = SubscribeStatusChanged,
            .metrics_sampled = SubscribeMetricsSampled,
            .object_received = ObjectReceived,
            .object_status_received = ObjectStatusReceived,
            .subgroup_ended = SubgroupEnded,
            .datagram_received = delivery == Delivery::kDatagram ? DatagramReceived : nullptr,
        };
        quicr_subscribe_track_handler_t* created_subscriber = nullptr;
        if (delivery == Delivery::kForwarding) {
            const quicr_forwarding_subscribe_track_handler_callbacks_t callbacks{
                .track_callbacks = track_callbacks,
                .subgroup_started = ForwardingStarted,
                .stream_bytes_forwarded = ForwardingData,
            };
            REQUIRE(quicr_forwarding_subscribe_track_handler_create(&callbacks,
                                                                    names.full_track_name.get(),
                                                                    0,
                                                                    QUICR_GROUP_ORDER_ASCENDING,
                                                                    nullptr,
                                                                    &created_subscriber) == QUICR_STATUS_OK);
        } else {
            REQUIRE(quicr_subscribe_track_handler_create(&track_callbacks,
                                                         names.full_track_name.get(),
                                                         0,
                                                         QUICR_GROUP_ORDER_ASCENDING,
                                                         nullptr,
                                                         &created_subscriber) == QUICR_STATUS_OK);
        }
        SubscribeTrack subscribe(created_subscriber, quicr_subscribe_track_handler_destroy);
        REQUIRE(quicr_session_manager_add_subscribe_track_handler(manager.get(), subscriber_session, subscribe.get()) ==
                QUICR_STATUS_OK);
        REQUIRE(subscriber.ready.Wait());
        REQUIRE(subscriber.subscribe_status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_OK);

        TrackContext publisher;
        const quicr_publish_track_handler_callbacks_t publish_callbacks{
            .user_data = &publisher,
            .status_changed = PublishStatusChanged,
            .metrics_sampled = PublishMetricsSampled,
        };
        quicr_publish_track_handler_t* created_publisher = nullptr;
        REQUIRE(quicr_publish_track_handler_create(&publish_callbacks,
                                                   names.full_track_name.get(),
                                                   delivery == Delivery::kDatagram ? QUICR_TRACK_MODE_DATAGRAM
                                                                                   : QUICR_TRACK_MODE_STREAM,
                                                   0,
                                                   0,
                                                   1000,
                                                   nullptr,
                                                   &created_publisher) == QUICR_STATUS_OK);
        PublishTrack publish(created_publisher, quicr_publish_track_handler_destroy);
        REQUIRE(quicr_session_manager_add_publish_track_handler(manager.get(), publisher_session, publish.get()) ==
                QUICR_STATUS_OK);
        REQUIRE(publisher.ready.Wait());
        REQUIRE(publisher.publish_status == QUICR_PUBLISH_TRACK_HANDLER_STATUS_OK);
        if (delivery == Delivery::kStream) {
            REQUIRE(publisher.metrics.Wait());
            REQUIRE(subscriber.metrics.Wait());
        }

        quicr_object_headers_t headers;
        quicr_object_headers_init(&headers);
        headers.group_id = 7;
        headers.object_id = 11;
        headers.payload_length = kPayload.size();
        headers.has_track_mode = true;
        headers.track_mode = delivery == Delivery::kDatagram ? QUICR_TRACK_MODE_DATAGRAM : QUICR_TRACK_MODE_STREAM;
        quicr_publish_object_status_t publish_status = QUICR_PUBLISH_OBJECT_STATUS_INTERNAL_ERROR;
        REQUIRE(quicr_publish_track_handler_publish_object(
                  publish.get(), &headers, { kPayload.data(), kPayload.size() }, nullptr, &publish_status) ==
                QUICR_STATUS_OK);
        REQUIRE(publish_status == QUICR_PUBLISH_OBJECT_STATUS_OK);

        if (delivery == Delivery::kDatagram) {
            REQUIRE(subscriber.datagram.Wait());
        } else if (delivery == Delivery::kForwarding) {
            REQUIRE(subscriber.forwarding_started.Wait());
            REQUIRE(subscriber.forwarding_data.Wait());
        } else {
            REQUIRE(subscriber.object.Wait());
            CHECK(subscriber.received_size == kPayload.size());
            CHECK(std::equal(kPayload.begin(), kPayload.end(), subscriber.received.begin()));
            CHECK(subscriber.group_id == headers.group_id);
            CHECK(subscriber.object_id == headers.object_id);

            headers.object_id = 12;
            headers.payload_length = 0;
            headers.status = QUICR_OBJECT_STATUS_DOES_NOT_EXIST;
            REQUIRE(quicr_publish_track_handler_publish_object(publish.get(), &headers, {}, nullptr, &publish_status) ==
                    QUICR_STATUS_OK);
            REQUIRE(subscriber.object.Wait());
            CHECK(subscriber.object_id == 12);
            CHECK(subscriber.status == QUICR_OBJECT_STATUS_DOES_NOT_EXIST);
        }

        if (delivery != Delivery::kDatagram) {
            REQUIRE(quicr_publish_track_handler_end_subgroup(publish.get(), 7, 0, true) == QUICR_STATUS_OK);
            REQUIRE(subscriber.subgroup.Wait());
        }

        CHECK(quicr_subscribe_track_handler_pause(subscribe.get()) == QUICR_STATUS_OK);
        CHECK(quicr_subscribe_track_handler_resume(subscribe.get()) == QUICR_STATUS_OK);
        CHECK(quicr_subscribe_track_handler_support_new_group_request(subscribe.get(), true) == QUICR_STATUS_OK);
        CHECK(quicr_subscribe_track_handler_request_new_group(subscribe.get(), 0) == QUICR_STATUS_OK);
        CHECK(quicr_session_update_subscribe_track_handler(subscriber_session, subscribe.get()) == QUICR_STATUS_OK);
        REQUIRE(quicr_session_manager_remove_subscribe_track_handler(
                  manager.get(), subscriber_session, subscribe.get()) == QUICR_STATUS_OK);
        REQUIRE(quicr_session_manager_add_subscribe_track_handler(manager.get(), subscriber_session, subscribe.get()) ==
                QUICR_STATUS_OK);
        REQUIRE(subscriber.ready.Wait());
        REQUIRE(subscriber.subscribe_status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_OK);
        CHECK(quicr_session_goaway_subscribe_track_handler(subscriber_session, nullptr, 100, subscribe.get()) ==
              QUICR_STATUS_OK);
        REQUIRE(quicr_session_manager_remove_subscribe_track_handler(
                  manager.get(), subscriber_session, subscribe.get()) == QUICR_STATUS_OK);
        REQUIRE(quicr_session_manager_remove_publish_track_handler(manager.get(), publisher_session, publish.get()) ==
                QUICR_STATUS_OK);
    }

    struct RequestContext
    {
        Event fetch_ready;
        Event fetch_object;
        Event namespace_ready;
        Event namespace_received;
        Event namespace_done;
        Event publish_namespace_ready;
        Event track_status_ready;
        quicr_fetch_track_handler_status_t fetch_status{ QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_NOT_CONNECTED };
        quicr_subscribe_namespace_handler_status_t namespace_status{
            QUICR_SUBSCRIBE_NAMESPACE_HANDLER_STATUS_NOT_SUBSCRIBED
        };
        quicr_publish_namespace_handler_status_t publish_namespace_status{
            QUICR_PUBLISH_NAMESPACE_HANDLER_STATUS_NOT_CONNECTED
        };
        quicr_track_status_handler_status_t track_status{ QUICR_TRACK_STATUS_HANDLER_STATUS_NOT_CONNECTED };
        std::size_t fetch_size{};
        std::size_t namespace_count{};
    };

    void FetchStatusChanged(quicr_fetch_track_handler_t*, const quicr_fetch_track_handler_status_t status, void* data)
    {
        auto& context = *static_cast<RequestContext*>(data);
        if (status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_OK ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_NOT_CONNECTED ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_ERROR ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_NOT_AUTHORIZED ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_CANCELLED ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_DONE_BY_FIN ||
            status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_DONE_BY_RESET) {
            context.fetch_status = status;
            context.fetch_ready.Signal();
        }
    }

    void FetchObjectReceived(const quicr_object_headers_t*,
                             const quicr_byte_span_t data,
                             const quicr_stream_header_properties_t*,
                             void* user_data)
    {
        auto& context = *static_cast<RequestContext*>(user_data);
        context.fetch_size += data.size;
        context.fetch_object.Signal();
    }

    void NamespaceStatusChanged(quicr_subscribe_namespace_handler_t*,
                                const quicr_subscribe_namespace_handler_status_t status,
                                void* user_data)
    {
        auto& context = *static_cast<RequestContext*>(user_data);
        context.namespace_status = status;
        context.namespace_ready.Signal();
    }

    void NamespaceReceived(quicr_subscribe_namespace_handler_t*,
                           const quicr_track_namespace_t* track_namespace,
                           void* user_data)
    {
        auto& context = *static_cast<RequestContext*>(user_data);
        context.namespace_count = quicr_track_namespace_count(track_namespace);
        context.namespace_received.Signal();
    }

    void NamespaceDoneReceived(quicr_subscribe_namespace_handler_t*, const quicr_track_namespace_t*, void* user_data)
    {
        static_cast<RequestContext*>(user_data)->namespace_done.Signal();
    }

    void PublishNamespaceStatusChanged(quicr_publish_namespace_handler_t*,
                                       const quicr_publish_namespace_handler_status_t status,
                                       void* user_data)
    {
        auto& context = *static_cast<RequestContext*>(user_data);
        if (status != QUICR_PUBLISH_NAMESPACE_HANDLER_STATUS_PENDING_RESPONSE &&
            status != QUICR_PUBLISH_NAMESPACE_HANDLER_STATUS_SENDING_DONE) {
            context.publish_namespace_status = status;
            context.publish_namespace_ready.Signal();
        }
    }

    void TrackStatusChanged(quicr_track_status_track_handler_t*,
                            const quicr_track_status_handler_status_t status,
                            void* user_data)
    {
        auto& context = *static_cast<RequestContext*>(user_data);
        if (status == QUICR_TRACK_STATUS_HANDLER_STATUS_OK || status == QUICR_TRACK_STATUS_HANDLER_STATUS_ERROR ||
            status == QUICR_TRACK_STATUS_HANDLER_STATUS_NOT_CONNECTED) {
            context.track_status = status;
            context.track_status_ready.Signal();
        }
    }

    struct ServerContext
    {
        void Cleanup()
        {
            if (publish_fetch != nullptr && publish_fetch_session != nullptr) {
                (void)quicr_session_unbind_publish_fetch_handler(publish_fetch_session, publish_fetch);
            }
            quicr_publish_response_destroy(publish_response);
            quicr_subscribe_track_handler_destroy(received_publish);
            relay_publishes.clear();
            quicr_publish_fetch_handler_destroy(publish_fetch);
            publish_response = nullptr;
            received_publish = nullptr;
            publish_fetch = nullptr;
            publish_fetch_session = nullptr;
        }

        ~ServerContext() { Cleanup(); }

        Event session_ready;
        Event fetch_received;
        Event joining_fetch_received;
        Event response_published;
        Event namespace_received;
        Event subscribe_namespace_received;
        Event subscribe_received;
        Event publish_received;
        Event track_status_received;
        Event publish_done;
        Event unsubscribe;
        Event publish_namespace_done;
        Event unsubscribe_namespace;
        quicr_session_t* session{};
        quicr_session_t* publish_fetch_session{};
        quicr_publish_fetch_handler_t* publish_fetch{};
        std::vector<PublishTrack> relay_publishes;
        quicr_subscribe_track_handler_t* received_publish{};
        quicr_publish_response_t* publish_response{};
        quicr_status_t joining_fetch_reply_status{ QUICR_STATUS_INTERNAL_ERROR };
    };

    void NewServerSession(quicr_session_manager_t*, quicr_session_t* session, void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        context.session = session;
        context.session_ready.Signal();
    }

    void StandaloneFetchReceived(quicr_session_t* session,
                                 const quicr_request_info_t request,
                                 const quicr_full_track_name_t* full_track_name,
                                 const quicr_standalone_fetch_attributes_t*,
                                 quicr_reply_t* reply,
                                 void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        context.fetch_received.Signal();
        context.publish_fetch_session = session;
        if (quicr_publish_fetch_handler_create(
              nullptr, full_track_name, 0, QUICR_GROUP_ORDER_ASCENDING, 1000, &context.publish_fetch) !=
              QUICR_STATUS_OK ||
            quicr_session_bind_publish_fetch_handler(session, request, context.publish_fetch) != QUICR_STATUS_OK) {
            (void)quicr_reply_reject(reply, QUICR_FETCH_ERROR_INTERNAL_ERROR, "failed to bind fetch response", nullptr);
            return;
        }

        quicr_object_headers_t headers;
        quicr_object_headers_init(&headers);
        headers.group_id = 3;
        headers.object_id = 4;
        headers.payload_length = kPayload.size();
        quicr_publish_object_status_t status = QUICR_PUBLISH_OBJECT_STATUS_INTERNAL_ERROR;
        if (quicr_publish_fetch_handler_publish_object(
              context.publish_fetch, &headers, { kPayload.data(), kPayload.size() }, &status) != QUICR_STATUS_OK ||
            status != QUICR_PUBLISH_OBJECT_STATUS_OK) {
            (void)quicr_reply_reject(
              reply, QUICR_FETCH_ERROR_INTERNAL_ERROR, "failed to publish fetch response", nullptr);
            return;
        }
        const quicr_fetch_response_t response{
            .has_largest_location = true,
            .largest_location = { .group = 3, .object = 4 },
            .publisher_default_group_order = QUICR_GROUP_ORDER_ASCENDING,
        };
        if (quicr_reply_accept_fetch(reply, &response) == QUICR_STATUS_OK) {
            context.response_published.Signal();
        }
    }

    void JoiningFetchReceived(quicr_session_t*,
                              const quicr_request_info_t,
                              const quicr_full_track_name_t*,
                              const quicr_joining_fetch_attributes_t*,
                              quicr_reply_t* reply,
                              void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        context.joining_fetch_reply_status =
          quicr_reply_reject(reply, QUICR_FETCH_ERROR_INVALID_RANGE, "intentional joining-fetch rejection", nullptr);
        context.joining_fetch_received.Signal();
    }

    void PublishNamespaceReceived(quicr_session_t*,
                                  const quicr_track_namespace_t* track_namespace,
                                  const quicr_publish_namespace_attributes_t*,
                                  quicr_reply_t* reply,
                                  void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        if (track_namespace != nullptr) {
            context.namespace_received.Signal();
            (void)quicr_reply_accept(reply);
        } else {
            (void)quicr_reply_reject(reply, QUICR_PUBLISH_NAMESPACE_ERROR_INTERNAL_ERROR, "missing namespace", nullptr);
        }
    }

    void SubscribeNamespaceReceived(quicr_session_t*,
                                    const quicr_track_namespace_t*,
                                    const quicr_subscribe_namespace_attributes_t* attributes,
                                    quicr_reply_t* reply,
                                    void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        const auto request_id = quicr_subscribe_namespace_attributes_request_id(attributes);
        quicr_filter_type_t filter_type = QUICR_FILTER_TYPE_NONE;
        quicr_filter_t filter{};
        CHECK(request_id != UINT64_MAX);
        CHECK(quicr_subscribe_namespace_attributes_filter_type(attributes, &filter_type) == QUICR_STATUS_OK);
        CHECK(quicr_subscribe_namespace_attributes_filter(attributes, &filter) == QUICR_STATUS_OK);
        context.subscribe_namespace_received.Signal();
        CHECK(quicr_reply_accept_track_namespaces(reply, nullptr) == QUICR_STATUS_OK);
    }

    void SubscribeReceived(quicr_session_t* session,
                           const quicr_request_info_t request,
                           const quicr_full_track_name_t* full_track_name,
                           const quicr_subscribe_attributes_t* attributes,
                           quicr_reply_t* reply,
                           void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        quicr_filter_t filter{};
        quicr_group_order_t publisher_group_order = QUICR_GROUP_ORDER_UNSPECIFIED;
        CHECK(quicr_subscribe_attributes_filter(attributes, &filter) == QUICR_STATUS_OK);
        CHECK(quicr_subscribe_attributes_priority(attributes) == 128);
        CHECK(quicr_subscribe_attributes_publisher_group_order(attributes, &publisher_group_order) == QUICR_STATUS_OK);
        CHECK(publisher_group_order == QUICR_GROUP_ORDER_ASCENDING);
        CHECK(quicr_subscribe_attributes_delivery_timeout(attributes) == 0);
        CHECK(quicr_subscribe_attributes_expires(attributes) == 0);
        CHECK(quicr_subscribe_attributes_forward(attributes));
        CHECK(!quicr_subscribe_attributes_is_publisher_initiated(attributes));
        const auto start_location = quicr_subscribe_attributes_start_location(attributes);
        CHECK(start_location.group == 0);
        CHECK(start_location.object == 0);
        CHECK(quicr_subscribe_attributes_rendezvous_timeout(attributes) == 0);
        quicr_publish_track_handler_t* created_relay_publish = nullptr;
        if (quicr_publish_track_handler_create(
              nullptr, full_track_name, QUICR_TRACK_MODE_STREAM, 0, 0, 1000, nullptr, &created_relay_publish) !=
            QUICR_STATUS_OK) {
            (void)quicr_reply_reject(reply, QUICR_REQUEST_ERROR_INTERNAL_ERROR, "failed to bind publisher", nullptr);
            return;
        }
        PublishTrack relay_publish(created_relay_publish, quicr_publish_track_handler_destroy);
        if (quicr_session_bind_publish_track_handler(
              session, request.connection_id, request.request_id, relay_publish.get(), true) != QUICR_STATUS_OK) {
            (void)quicr_reply_reject(reply, QUICR_REQUEST_ERROR_INTERNAL_ERROR, "failed to bind publisher", nullptr);
            return;
        }
        context.relay_publishes.push_back(std::move(relay_publish));
        context.subscribe_received.Signal();
        const quicr_subscribe_response_t response{};
        CHECK(quicr_reply_accept_subscribe(reply, &response) == QUICR_STATUS_OK);
    }

    void PublishReceived(quicr_session_t*,
                         const quicr_request_info_t,
                         const quicr_publish_attributes_t* attributes,
                         const quicr_subscribe_namespace_handler_t*,
                         quicr_reply_t* reply,
                         void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        const auto* full_track_name = quicr_publish_attributes_full_track_name(attributes);
        quicr_token_t token{};
        quicr_group_order_t group_order = QUICR_GROUP_ORDER_UNSPECIFIED;
        std::uint64_t delivery_timeout = 0;
        CHECK(quicr_publish_attributes_track_alias(attributes) != 0);
        CHECK(quicr_publish_attributes_auth_token_count(attributes) == 0);
        CHECK(quicr_publish_attributes_auth_token(attributes, 0, &token) == QUICR_STATUS_INVALID_ARGUMENT);
        CHECK(quicr_publish_attributes_forward(attributes));
        CHECK(quicr_publish_attributes_group_order(attributes, &group_order) == QUICR_STATUS_OK);
        CHECK(group_order == QUICR_GROUP_ORDER_ASCENDING);
        CHECK(quicr_publish_attributes_dynamic_groups(attributes));
        CHECK(quicr_publish_attributes_publisher_priority(attributes) == 0);
        const auto* extensions = quicr_publish_attributes_track_extensions(attributes);
        REQUIRE(extensions != nullptr);
        CHECK(quicr_track_extensions_count(extensions) == 4);
        CHECK(quicr_track_extensions_immutable_count(extensions) == 0);
        CHECK(quicr_publish_attributes_delivery_timeout(attributes, &delivery_timeout));
        if (full_track_name == nullptr ||
            quicr_subscribe_track_handler_create(
              nullptr, full_track_name, 0, QUICR_GROUP_ORDER_UNSPECIFIED, nullptr, &context.received_publish) !=
              QUICR_STATUS_OK ||
            quicr_publish_response_create(context.received_publish, &context.publish_response) != QUICR_STATUS_OK) {
            (void)quicr_reply_reject(reply, QUICR_PUBLISH_ERROR_INTERNAL_ERROR, "failed to accept publish", nullptr);
            return;
        }
        context.publish_received.Signal();
        CHECK(quicr_reply_accept_publish(reply, context.publish_response) == QUICR_STATUS_OK);
    }

    void TrackStatusReceived(quicr_session_t*, const quicr_full_track_name_t*, quicr_reply_t* reply, void* user_data)
    {
        auto& context = *static_cast<ServerContext*>(user_data);
        context.track_status_received.Signal();
        const quicr_track_status_response_t response{
            .has_largest_location = true,
            .largest_location = { .group = 8, .object = 9 },
        };
        CHECK(quicr_reply_accept_track_status(reply, &response) == QUICR_STATUS_OK);
    }

    void PublishDoneReceived(quicr_session_t*, const quicr_request_info_t, void* user_data)
    {
        static_cast<ServerContext*>(user_data)->publish_done.Signal();
    }

    void UnsubscribeReceived(quicr_session_t*, const quicr_request_info_t, void* user_data)
    {
        static_cast<ServerContext*>(user_data)->unsubscribe.Signal();
    }

    void PublishNamespaceDoneReceived(quicr_session_t*, const quicr_request_info_t, void* user_data)
    {
        static_cast<ServerContext*>(user_data)->publish_namespace_done.Signal();
    }

    void UnsubscribeNamespaceReceived(quicr_session_t*, const quicr_track_namespace_t* track_namespace, void* user_data)
    {
        if (track_namespace != nullptr) {
            static_cast<ServerContext*>(user_data)->unsubscribe_namespace.Signal();
        }
    }

} // namespace

TEST_CASE("C session lifecycle and metrics interoperate with the C++ relay")
{
    RelayFixture relay;
    SessionContext context;
    const quicr_session_manager_callbacks_t manager_callbacks{
        .user_data = &context,
        .session_removed = SessionRemoved,
    };
    quicr_session_manager_t* created_manager = nullptr;
    REQUIRE(quicr_session_manager_create(&manager_callbacks, &created_manager) == QUICR_STATUS_OK);
    Manager manager(created_manager, quicr_session_manager_destroy);
    auto* session = AddClient(manager.get(), relay.ConnectUri(), "c-api-session", context, 10);
    quicr_session_status_t status = QUICR_SESSION_STATUS_NOT_CONNECTED;
    CHECK(quicr_session_get_status(session, &status) == QUICR_STATUS_OK);
    CHECK(status == QUICR_SESSION_STATUS_READY);
    REQUIRE(context.metrics.Wait());
    REQUIRE(quicr_session_goaway(session, nullptr, 0, nullptr) == QUICR_STATUS_OK);
    REQUIRE(quicr_session_disconnect(session) == QUICR_STATUS_OK);
    REQUIRE(context.removed.Wait());
}

TEST_CASE("C stream handlers cover object, status, subgroup, metrics, and controls")
{
    RunPublishSubscribe(Delivery::kStream);
}

TEST_CASE("C datagram handlers cover the datagram adapter")
{
    RunPublishSubscribe(Delivery::kDatagram);
}

TEST_CASE("C forwarding handlers cover subgroup and byte adapters")
{
    RunPublishSubscribe(Delivery::kForwarding);
}

TEST_CASE("C fetch, namespace, and track-status handlers interoperate with the C++ relay")
{
    RelayFixture relay;
    quicr_test::TestServer::FetchResponseData fetch_data;
    fetch_data.headers.group_id = 1;
    fetch_data.headers.object_id = 2;
    fetch_data.headers.payload_length = 3;
    fetch_data.payload = { 1, 2, 3 };
    relay.server->SetFetchResponseData({ fetch_data });
    relay.server->AddKnownPublishedNamespace(quicr::TrackNamespace(std::vector<std::string>{ "c-api", "known" }));
    relay.server->SetTrackStatusResponse(quicr::TrackStatusResponse{
      .largest_location = quicr::messages::Location{ 1, 2 },
    });

    SessionContext session_context;
    RequestContext context;
    quicr_session_manager_t* created_manager = nullptr;
    REQUIRE(quicr_session_manager_create(nullptr, &created_manager) == QUICR_STATUS_OK);
    Manager manager(created_manager, quicr_session_manager_destroy);
    auto* session = AddClient(manager.get(), relay.ConnectUri(), "c-api-requests", session_context);
    Names names("requests");

    const quicr_location_t start{ .group = 0, .object = 0 };
    const quicr_fetch_end_location_t end{ .group = 100, .has_object = false };
    const quicr_fetch_track_handler_callbacks_t fetch_callbacks{
        .user_data = &context,
        .status_changed = FetchStatusChanged,
        .object_received = FetchObjectReceived,
    };
    quicr_fetch_track_handler_t* created_fetch = nullptr;
    REQUIRE(
      quicr_fetch_track_handler_create(
        &fetch_callbacks, names.full_track_name.get(), 0, &start, &end, QUICR_GROUP_ORDER_ASCENDING, &created_fetch) ==
      QUICR_STATUS_OK);
    FetchTrack fetch(created_fetch, quicr_fetch_track_handler_destroy);
    REQUIRE(quicr_session_manager_add_fetch_track_handler(manager.get(), session, fetch.get()) == QUICR_STATUS_OK);
    REQUIRE(context.fetch_ready.Wait());
    REQUIRE(context.fetch_status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_OK);
    REQUIRE(context.fetch_object.Wait());
    CHECK(context.fetch_size == 3);

    const quicr_subscribe_namespace_handler_callbacks_t namespace_callbacks{
        .user_data = &context,
        .status_changed = NamespaceStatusChanged,
        .namespace_received = NamespaceReceived,
    };
    quicr_subscribe_namespace_handler_t* created_subscribe_namespace = nullptr;
    REQUIRE(quicr_subscribe_namespace_handler_create(&namespace_callbacks,
                                                     names.name_space.get(),
                                                     QUICR_SUBSCRIBE_NAMESPACE_MODE_NAMESPACES,
                                                     nullptr,
                                                     &created_subscribe_namespace) == QUICR_STATUS_OK);
    SubscribeNamespace subscribe_namespace(created_subscribe_namespace, quicr_subscribe_namespace_handler_destroy);
    REQUIRE(quicr_session_manager_add_subscribe_namespace_handler(manager.get(), session, subscribe_namespace.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(context.namespace_ready.Wait());
    REQUIRE(context.namespace_status == QUICR_SUBSCRIBE_NAMESPACE_HANDLER_STATUS_OK);
    REQUIRE(context.namespace_received.Wait());
    CHECK(context.namespace_count == 1);

    const quicr_publish_namespace_handler_callbacks_t publish_namespace_callbacks{
        .user_data = &context,
        .status_changed = PublishNamespaceStatusChanged,
    };
    quicr_publish_namespace_handler_t* created_publish_namespace = nullptr;
    REQUIRE(quicr_publish_namespace_handler_create(
              &publish_namespace_callbacks, names.name_space.get(), &created_publish_namespace) == QUICR_STATUS_OK);
    PublishNamespace publish_namespace(created_publish_namespace, quicr_publish_namespace_handler_destroy);
    REQUIRE(quicr_session_manager_add_publish_namespace_handler(manager.get(), session, publish_namespace.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(context.publish_namespace_ready.Wait());
    REQUIRE(context.publish_namespace_status == QUICR_PUBLISH_NAMESPACE_HANDLER_STATUS_OK);

    const quicr_track_status_handler_callbacks_t track_status_callbacks{
        .user_data = &context,
        .status_changed = TrackStatusChanged,
    };
    quicr_track_status_track_handler_t* created_track_status = nullptr;
    REQUIRE(quicr_track_status_handler_create(
              &track_status_callbacks, names.full_track_name.get(), &created_track_status) == QUICR_STATUS_OK);
    TrackStatus track_status(created_track_status, quicr_track_status_handler_destroy);
    REQUIRE(quicr_session_manager_add_track_status_track_handler(manager.get(), session, track_status.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(context.track_status_ready.Wait());
    REQUIRE(context.track_status == QUICR_TRACK_STATUS_HANDLER_STATUS_OK);
    bool has_response = false;
    quicr_track_status_response_t response{};
    REQUIRE(quicr_track_status_handler_get_response(track_status.get(), &has_response, &response, nullptr) ==
            QUICR_STATUS_OK);
    CHECK(has_response);
    CHECK(response.has_largest_location);
    CHECK(response.largest_location.group == 1);
    CHECK(response.largest_location.object == 2);

    REQUIRE(quicr_session_manager_remove_track_status_track_handler(manager.get(), session, track_status.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(quicr_session_manager_remove_publish_namespace_handler(manager.get(), session, publish_namespace.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(quicr_session_manager_remove_subscribe_namespace_handler(
              manager.get(), session, subscribe_namespace.get()) == QUICR_STATUS_OK);
    REQUIRE(quicr_session_manager_remove_fetch_track_handler(manager.get(), session, fetch.get()) == QUICR_STATUS_OK);
}

TEST_CASE("C track-status rejection preserves error code and reason")
{
    RelayFixture relay;
    static constexpr char kReason[] = "intentional C API rejection";
    relay.server->SetTrackStatusError(
      quicr::Error<quicr::RequestErrorCode>{ quicr::RequestErrorCode::kDoesNotExist, kReason });

    SessionContext session_context;
    RequestContext context;
    quicr_session_manager_t* created_manager = nullptr;
    REQUIRE(quicr_session_manager_create(nullptr, &created_manager) == QUICR_STATUS_OK);
    Manager manager(created_manager, quicr_session_manager_destroy);
    auto* session = AddClient(manager.get(), relay.ConnectUri(), "c-api-rejection", session_context);
    Names names("rejection");
    const quicr_track_status_handler_callbacks_t callbacks{
        .user_data = &context,
        .status_changed = TrackStatusChanged,
    };
    quicr_track_status_track_handler_t* created_handler = nullptr;
    REQUIRE(quicr_track_status_handler_create(&callbacks, names.full_track_name.get(), &created_handler) ==
            QUICR_STATUS_OK);
    TrackStatus handler(created_handler, quicr_track_status_handler_destroy);
    REQUIRE(quicr_session_manager_add_track_status_track_handler(manager.get(), session, handler.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(context.track_status_ready.Wait());
    REQUIRE(context.track_status == QUICR_TRACK_STATUS_HANDLER_STATUS_ERROR);

    quicr_error_code_t code = 0;
    std::size_t required = 0;
    REQUIRE(quicr_track_status_handler_get_error(handler.get(), &code, nullptr, &required) == QUICR_STATUS_OK);
    CHECK(code == QUICR_ERROR_DOES_NOT_EXIST);
    REQUIRE(required == sizeof(kReason));
    std::vector<char> reason(required);
    auto capacity = reason.size();
    REQUIRE(quicr_track_status_handler_get_error(handler.get(), &code, reason.data(), &capacity) == QUICR_STATUS_OK);
    CHECK(code == QUICR_ERROR_DOES_NOT_EXIST);
    CHECK(capacity == required);
    CHECK(reason.back() == '\0');
    CHECK(std::string_view(reason.data(), reason.size() - 1) == kReason);

    REQUIRE(quicr_session_manager_remove_track_status_track_handler(manager.get(), session, handler.get()) ==
            QUICR_STATUS_OK);
}

TEST_CASE("C server callbacks accept fetch and namespace requests from a C client")
{
    const auto base_port = quicr_test::GetTestPort();
    REQUIRE(base_port < std::numeric_limits<std::uint16_t>::max());
    const auto port = static_cast<std::uint16_t>(base_port + 1);
    const auto uri = quicr::format("moq://{}:{}/relay", quicr_test::kIp, port);
    ServerContext server_context;
    SessionContext client_context;
    RequestContext request_context;
    TrackContext subscriber_context;
    TrackContext publisher_context;
    const quicr_session_manager_callbacks_t manager_callbacks{
        .user_data = &server_context,
        .new_server_session = NewServerSession,
    };
    quicr_session_manager_t* created_server_manager = nullptr;
    REQUIRE(quicr_session_manager_create(&manager_callbacks, &created_server_manager) == QUICR_STATUS_OK);
    Manager server_manager(created_server_manager, quicr_session_manager_destroy);

    quicr_server_config_t server_config;
    quicr_server_config_init(&server_config);
    server_config.endpoint_id = "c-api-server";
    server_config.bind_ip = quicr_test::kIp.data();
    server_config.port = port;
    server_config.transport_config.tls_cert_filename = "server-cert.pem";
    server_config.transport_config.tls_key_filename = "server-key.pem";
    server_config.transport_config.metrics_sample_ms = kInactiveMetricsSampleMs;
    const quicr_session_callbacks_t server_callbacks{
        .user_data = &server_context,
        .setup_received = AcceptSetup,
        .publish_received = PublishReceived,
        .publish_namespace_received = PublishNamespaceReceived,
        .standalone_fetch_received = StandaloneFetchReceived,
        .joining_fetch_received = JoiningFetchReceived,
        .track_status_received = TrackStatusReceived,
        .subscribe_namespace_received = SubscribeNamespaceReceived,
        .subscribe_received = SubscribeReceived,
        .publish_done_received = PublishDoneReceived,
        .unsubscribe_received = UnsubscribeReceived,
        .publish_namespace_done_received = PublishNamespaceDoneReceived,
        .unsubscribe_namespace_received = UnsubscribeNamespaceReceived,
    };
    REQUIRE(quicr_session_manager_add_server(server_manager.get(), &server_config, &server_callbacks) ==
            QUICR_STATUS_OK);

    quicr_session_manager_t* created_client_manager = nullptr;
    REQUIRE(quicr_session_manager_create(nullptr, &created_client_manager) == QUICR_STATUS_OK);
    Manager client_manager(created_client_manager, quicr_session_manager_destroy);
    auto server_cleanup = std::unique_ptr<ServerContext, void (*)(ServerContext*)>(
      &server_context, [](ServerContext* context) { context->Cleanup(); });
    auto* client_session = AddClient(client_manager.get(), uri, "c-api-server-client", client_context);
    REQUIRE(server_context.session_ready.Wait());
    Names names("server");

    const quicr_subscribe_track_handler_callbacks_t subscribe_callbacks{
        .user_data = &subscriber_context,
        .status_changed = SubscribeStatusChanged,
        .object_received = ObjectReceived,
    };
    quicr_subscribe_track_handler_t* created_subscribe = nullptr;
    REQUIRE(quicr_subscribe_track_handler_create(&subscribe_callbacks,
                                                 names.full_track_name.get(),
                                                 0,
                                                 QUICR_GROUP_ORDER_ASCENDING,
                                                 nullptr,
                                                 &created_subscribe) == QUICR_STATUS_OK);
    SubscribeTrack subscribe(created_subscribe, quicr_subscribe_track_handler_destroy);
    REQUIRE(quicr_session_manager_add_subscribe_track_handler(client_manager.get(), client_session, subscribe.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(server_context.subscribe_received.Wait());
    REQUIRE(subscriber_context.ready.Wait());
    REQUIRE(subscriber_context.subscribe_status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_OK);

    const quicr_publish_track_handler_callbacks_t publish_callbacks{
        .user_data = &publisher_context,
        .status_changed = PublishStatusChanged,
    };
    quicr_publish_track_handler_t* created_publish = nullptr;
    REQUIRE(quicr_publish_track_handler_create(&publish_callbacks,
                                               names.full_track_name.get(),
                                               QUICR_TRACK_MODE_STREAM,
                                               0,
                                               0,
                                               1000,
                                               nullptr,
                                               &created_publish) == QUICR_STATUS_OK);
    PublishTrack publish(created_publish, quicr_publish_track_handler_destroy);
    REQUIRE(quicr_session_manager_add_publish_track_handler(client_manager.get(), client_session, publish.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(server_context.publish_received.Wait());
    REQUIRE(publisher_context.ready.Wait());
    REQUIRE(publisher_context.publish_status == QUICR_PUBLISH_TRACK_HANDLER_STATUS_OK);

    quicr_object_headers_t server_headers;
    quicr_object_headers_init(&server_headers);
    server_headers.group_id = 5;
    server_headers.object_id = 6;
    server_headers.payload_length = kPayload.size();
    quicr_publish_object_status_t server_publish_status = QUICR_PUBLISH_OBJECT_STATUS_INTERNAL_ERROR;
    REQUIRE(!server_context.relay_publishes.empty());
    REQUIRE(quicr_publish_track_handler_publish_object(server_context.relay_publishes.back().get(),
                                                       &server_headers,
                                                       { kPayload.data(), kPayload.size() },
                                                       nullptr,
                                                       &server_publish_status) == QUICR_STATUS_OK);
    REQUIRE(server_publish_status == QUICR_PUBLISH_OBJECT_STATUS_OK);
    REQUIRE(subscriber_context.object.Wait());

    const quicr_location_t start{ .group = 0, .object = 0 };
    const quicr_fetch_end_location_t end{ .group = 10, .has_object = false };
    const quicr_fetch_track_handler_callbacks_t fetch_callbacks{
        .user_data = &request_context,
        .status_changed = FetchStatusChanged,
        .object_received = FetchObjectReceived,
    };
    quicr_fetch_track_handler_t* created_fetch = nullptr;
    REQUIRE(
      quicr_fetch_track_handler_create(
        &fetch_callbacks, names.full_track_name.get(), 0, &start, &end, QUICR_GROUP_ORDER_ASCENDING, &created_fetch) ==
      QUICR_STATUS_OK);
    FetchTrack fetch(created_fetch, quicr_fetch_track_handler_destroy);
    REQUIRE(quicr_session_manager_add_fetch_track_handler(client_manager.get(), client_session, fetch.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(server_context.fetch_received.Wait());
    REQUIRE(server_context.response_published.Wait());
    REQUIRE(request_context.fetch_ready.Wait());
    REQUIRE(request_context.fetch_status == QUICR_SUBSCRIBE_TRACK_HANDLER_STATUS_OK);
    REQUIRE(request_context.fetch_object.Wait());
    CHECK(request_context.fetch_size == kPayload.size());

    const quicr_publish_namespace_handler_callbacks_t namespace_callbacks{
        .user_data = &request_context,
        .status_changed = PublishNamespaceStatusChanged,
    };
    quicr_publish_namespace_handler_t* created_namespace = nullptr;
    REQUIRE(quicr_publish_namespace_handler_create(&namespace_callbacks, names.name_space.get(), &created_namespace) ==
            QUICR_STATUS_OK);
    PublishNamespace publish_namespace(created_namespace, quicr_publish_namespace_handler_destroy);
    REQUIRE(quicr_session_manager_add_publish_namespace_handler(
              client_manager.get(), client_session, publish_namespace.get()) == QUICR_STATUS_OK);
    REQUIRE(server_context.namespace_received.Wait());
    REQUIRE(request_context.publish_namespace_ready.Wait());
    REQUIRE(request_context.publish_namespace_status == QUICR_PUBLISH_NAMESPACE_HANDLER_STATUS_OK);

    const quicr_subscribe_namespace_handler_callbacks_t subscribe_namespace_callbacks{
        .user_data = &request_context,
        .status_changed = NamespaceStatusChanged,
        .namespace_received = NamespaceReceived,
        .namespace_done_received = NamespaceDoneReceived,
    };
    quicr_subscribe_namespace_handler_t* created_subscribe_namespace = nullptr;
    REQUIRE(quicr_subscribe_namespace_handler_create(&subscribe_namespace_callbacks,
                                                     names.name_space.get(),
                                                     QUICR_SUBSCRIBE_NAMESPACE_MODE_NAMESPACES,
                                                     nullptr,
                                                     &created_subscribe_namespace) == QUICR_STATUS_OK);
    SubscribeNamespace subscribe_namespace(created_subscribe_namespace, quicr_subscribe_namespace_handler_destroy);
    REQUIRE(quicr_session_manager_add_subscribe_namespace_handler(
              client_manager.get(), client_session, subscribe_namespace.get()) == QUICR_STATUS_OK);
    REQUIRE(request_context.namespace_ready.Wait());
    REQUIRE(request_context.namespace_status == QUICR_SUBSCRIBE_NAMESPACE_HANDLER_STATUS_OK);
    REQUIRE(server_context.subscribe_namespace_received.Wait());
    REQUIRE(quicr_session_send_namespace(server_context.session, names.name_space.get()) == QUICR_STATUS_OK);
    REQUIRE(request_context.namespace_received.Wait());
    REQUIRE(quicr_session_send_namespace_done(server_context.session, names.name_space.get()) == QUICR_STATUS_OK);
    REQUIRE(request_context.namespace_done.Wait());

    const quicr_track_status_handler_callbacks_t status_callbacks{
        .user_data = &request_context,
        .status_changed = TrackStatusChanged,
    };
    quicr_track_status_track_handler_t* created_status = nullptr;
    REQUIRE(quicr_track_status_handler_create(&status_callbacks, names.full_track_name.get(), &created_status) ==
            QUICR_STATUS_OK);
    TrackStatus status(created_status, quicr_track_status_handler_destroy);
    REQUIRE(quicr_session_manager_add_track_status_track_handler(client_manager.get(), client_session, status.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(server_context.track_status_received.Wait());
    REQUIRE(request_context.track_status_ready.Wait());
    REQUIRE(request_context.track_status == QUICR_TRACK_STATUS_HANDLER_STATUS_OK);

    {
        quicr::SessionManager cpp_manager;
        auto callbacks = ReadyClientCallbacks::Create();
        auto ready = callbacks->Ready();
        auto config = quicr_test::MakeTestClientConfig("moq");
        config.connect_uri = uri;
        config.transport_config.metrics_sample_ms = kInactiveMetricsSampleMs;
        const auto cpp_session = cpp_manager.AddTransport(config, callbacks).lock();
        REQUIRE(cpp_session != nullptr);
        REQUIRE(ready.wait_for(TestTimeout()) == std::future_status::ready);
        const quicr::FullTrackName joining_name{
            quicr::TrackNamespace(std::vector<std::string>{ "c-api" }),
            std::vector<std::uint8_t>{ 's', 'e', 'r', 'v', 'e', 'r' },
        };
        const auto joining = JoiningSubscribeHandler::Create(joining_name);
        cpp_manager.AddHandler(cpp_session, joining);
        REQUIRE(server_context.subscribe_received.Wait());
        REQUIRE(server_context.joining_fetch_received.Wait());
        REQUIRE(server_context.joining_fetch_reply_status == QUICR_STATUS_OK);
        REQUIRE(server_context.relay_publishes.size() == 2);
        cpp_manager.RemoveHandler(cpp_session, joining);
    }

    REQUIRE(server_context.publish_fetch != nullptr);
    CHECK(quicr_session_unbind_publish_fetch_handler(server_context.publish_fetch_session,
                                                     server_context.publish_fetch) == QUICR_STATUS_OK);
    server_context.publish_fetch_session = nullptr;

    REQUIRE(quicr_session_manager_remove_publish_track_handler(client_manager.get(), client_session, publish.get()) ==
            QUICR_STATUS_OK);
    REQUIRE(server_context.publish_done.Wait());
    publish.reset();
    REQUIRE(quicr_session_manager_remove_subscribe_track_handler(
              client_manager.get(), client_session, subscribe.get()) == QUICR_STATUS_OK);
    REQUIRE(server_context.unsubscribe.Wait());
    subscribe.reset();
    REQUIRE(quicr_session_manager_remove_publish_namespace_handler(
              client_manager.get(), client_session, publish_namespace.get()) == QUICR_STATUS_OK);
    REQUIRE(server_context.publish_namespace_done.Wait());
    publish_namespace.reset();
    REQUIRE(quicr_session_manager_remove_subscribe_namespace_handler(
              client_manager.get(), client_session, subscribe_namespace.get()) == QUICR_STATUS_OK);
    REQUIRE(server_context.unsubscribe_namespace.Wait());
    subscribe_namespace.reset();

    REQUIRE(quicr_session_manager_remove_track_status_track_handler(
              client_manager.get(), client_session, status.get()) == QUICR_STATUS_OK);
    status.reset();
    REQUIRE(quicr_session_manager_remove_fetch_track_handler(client_manager.get(), client_session, fetch.get()) ==
            QUICR_STATUS_OK);
    fetch.reset();

    server_cleanup.reset();
}
