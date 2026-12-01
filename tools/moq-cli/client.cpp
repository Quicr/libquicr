// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "helper_functions.h"
#include "spdlog_logger.h"

#include <cxxopts.hpp>
#include <quicr/containers/cache.h>
#include <quicr/handlers/publish_fetch_handler.h>
#include <quicr/log.h>
#include <quicr/messages/object.h>
#include <quicr/session.h>
#include <quicr/session_callbacks.h>
#include <quicr/session_manager.h>
#include <quicr/utilities/defer.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <regex>
#include <set>
#include <thread>

using namespace std::chrono_literals;

void
PublishWithHandler(const std::shared_ptr<quicr::Session>& session,
                   const std::shared_ptr<quicr::PublishTrackHandler> track_handler,
                   std::atomic_bool& stop);

/**
 * @brief Defines an object received from an announcer that lives in the cache.
 */
struct CacheObject
{
    quicr::ObjectHeaders headers;
    quicr::Bytes data;

    bool operator<(const CacheObject& other) const noexcept { return headers.object_id < other.headers.object_id; }
};

namespace qclient_vars {
    bool publish_clock{ false };
    std::optional<uint64_t> track_alias; /// Track alias to use for subscribe
    std::optional<uint64_t> new_group_request_id;
    bool add_gaps = false;
    bool req_track_status = false;
    bool subgroup_test{ false };
    std::size_t subgroup_test_num_groups{ 2 };
    std::size_t subgroup_test_num_subgroups{ 3 };
    std::size_t subgroup_test_messages_per_phase{ 10 };
    std::chrono::milliseconds subgroup_test_interval_ms(100);
    std::chrono::milliseconds cache_duration_ms(180000);
    std::unordered_map<std::uint64_t, quicr::Cache<std::uint64_t, std::set<CacheObject>>> cache;
    std::shared_ptr<quicr::Clock> tick_service = quicr::Clock::Create();
    std::optional<std::filesystem::path> watch_path;
    std::chrono::milliseconds watch_interval_ms(5000);
    std::uint8_t publisher_priority{ 200 };
    std::uint8_t subscriber_priority{ 129 };
    std::shared_ptr<quicr::Logger> logger = std::make_shared<SpdlogLogger>("MOQ-CLI");

}

/**
 * @brief  Subscribe track handler
 * @details Subscribe track handler used for the subscribe command line option.
 */
class MySubscribeTrackHandler : public quicr::SubscribeTrackHandler
{
  public:
    MySubscribeTrackHandler(const quicr::FullTrackName& full_track_name,
                            const std::optional<JoiningFetch>& joining_fetch,
                            bool publisher_initiated = false)
      : SubscribeTrackHandler(full_track_name,
                              0,
                              quicr::messages::GroupOrder::kAscending,
                              std::monostate{},
                              joining_fetch,
                              publisher_initiated)
    {
    }

    virtual ~MySubscribeTrackHandler() = default;

    void ObjectReceived(const quicr::ObjectHeaders& hdr,
                        quicr::BytesSpan data,
                        std::optional<quicr::messages::StreamHeaderProperties>) override
    {
        std::stringstream ext;

        if (hdr.extensions) {
            ext << "mutable hdrs: ";

            for (const auto& [type, values] : hdr.extensions.value()) {
                for (const auto& value : values) {
                    ext << std::hex << std::setfill('0') << std::setw(2) << type;
                    ext << " = " << std::dec << std::setw(0) << uint64_t(quicr::UintVar(value)) << " ";
                }
            }
        }

        if (hdr.immutable_extensions) {
            ext << "immutable hdrs: ";

            for (const auto& [type, values] : hdr.immutable_extensions.value()) {
                for (const auto& value : values) {
                    ext << std::hex << std::setfill('0') << std::setw(2) << type;
                    ext << " = " << std::dec << std::setw(0) << uint64_t(quicr::UintVar(value)) << " ";
                }
            }
        }

        std::string msg(data.begin(), data.end());

        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Received pri: {} message: {} Group:{}, Subgroup: {} Object:{} - {}",
                          hdr.priority.value_or(0),
                          ext.str(),
                          hdr.group_id,
                          hdr.subgroup_id,
                          hdr.object_id,
                          msg);

        if (qclient_vars::new_group_request_id.has_value() && not new_group_requested_) {
            QUICR_LOGGER_INFO(qclient_vars::logger,
                              "Track alias: {} requesting new group {}",
                              GetTrackAlias().value(),
                              qclient_vars::new_group_request_id.value());
            RequestNewGroup(qclient_vars::new_group_request_id.value());
            new_group_requested_ = true;
        }
    }

    void StatusChanged(Status status) override
    {
        switch (status) {
            case Status::kOk: {
                if (auto track_alias = GetTrackAlias(); track_alias.has_value()) {
                    QUICR_LOGGER_INFO(qclient_vars::logger, "Track alias: {0} is ready to read", track_alias.value());
                }
            } break;

            default:
                break;
        }
    }

  private:
    bool new_group_requested_ = false;
};

/**
 * @brief Publish track handler
 * @details Publish track handler used for the publish command line option
 */
class MyPublishTrackHandler : public quicr::PublishTrackHandler
{
    MyPublishTrackHandler(const quicr::FullTrackName& full_track_name,
                          quicr::TrackMode track_mode,
                          uint8_t default_priority,
                          uint32_t default_ttl)
      : quicr::PublishTrackHandler(full_track_name, track_mode, default_priority, default_priority, default_ttl)
    {
    }

  public:
    static std::shared_ptr<MyPublishTrackHandler> Create(const quicr::FullTrackName& full_track_name,
                                                         quicr::TrackMode track_mode,
                                                         uint8_t default_priority,
                                                         uint32_t default_ttl)
    {
        return std::shared_ptr<MyPublishTrackHandler>(
          new MyPublishTrackHandler(full_track_name, track_mode, default_priority, default_ttl));
    }

    void StatusChanged(Status status) override
    {
        auto track_alias_opt = GetTrackAlias();
        if (!track_alias_opt.has_value()) {
            QUICR_LOGGER_WARN(qclient_vars::logger,
                              "StatusChanged called but track alias not available, status: {}",
                              static_cast<int>(status));
            return;
        }
        const auto alias = track_alias_opt.value();
        switch (status) {
            case Status::kOk: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track alias: {0} is ready to send", alias);
                break;
            }
            case Status::kNoSubscribers: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track alias: {0} has no subscribers", alias);
                break;
            }
            case Status::kNewGroupRequested: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track alias: {0} has new group request", alias);
                break;
            }
            case Status::kSubscriptionUpdated: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track alias: {0} has updated subscription", alias);
                break;
            }
            case Status::kPaused: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track alias: {0} is paused", alias);
                break;
            }
            case Status::kPendingPublishOk: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track alias: {0} is pending publish ok", alias);
                break;
            }

            default:
                QUICR_LOGGER_INFO(
                  qclient_vars::logger, "Publish track alias: {0} has status {1}", alias, static_cast<int>(status));
                break;
        }
    }

    PublishObjectStatus PublishObject(const quicr::ObjectHeaders& object_headers,
                                      quicr::BytesSpan data,
                                      std::optional<quicr::messages::StreamHeaderProperties> = std::nullopt) override
    {
        auto track_alias = GetTrackAlias();

        // Cache Object
        if (!qclient_vars::cache.contains(*track_alias)) {
            qclient_vars::cache.emplace(
              *track_alias,
              quicr::Cache<std::uint64_t, std::set<CacheObject>>{
                static_cast<std::size_t>(qclient_vars::cache_duration_ms.count()), 1000, qclient_vars::tick_service });
        }

        CacheObject object{ object_headers, { data.begin(), data.end() } };

        if (auto group = qclient_vars::cache.at(*track_alias).Get(object_headers.group_id)) {
            group->insert(std::move(object));
        } else {
            qclient_vars::cache.at(*track_alias)
              .Insert(object_headers.group_id, { std::move(object) }, qclient_vars::cache_duration_ms.count());
        }

        return quicr::PublishTrackHandler::PublishObject(object_headers, data);
    }
};

class MyFetchTrackHandler : public quicr::FetchTrackHandler
{
    MyFetchTrackHandler(const quicr::FullTrackName& full_track_name,
                        quicr::messages::Location start_location,
                        quicr::messages::FetchEndLocation end_location)
      : FetchTrackHandler(full_track_name, 3, start_location, end_location)
    {
    }

  public:
    static auto Create(const quicr::FullTrackName& full_track_name,
                       quicr::messages::Location start_location,
                       quicr::messages::FetchEndLocation end_location)
    {
        return std::shared_ptr<MyFetchTrackHandler>(
          new MyFetchTrackHandler(full_track_name, start_location, end_location));
    }

    void ObjectReceived(const quicr::ObjectHeaders& headers,
                        quicr::BytesSpan data,
                        std::optional<quicr::messages::StreamHeaderProperties>) override
    {
        std::string msg(data.begin(), data.end());
        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Received fetched object group_id: {} object_id: {} value: {}",
                          headers.group_id,
                          headers.object_id,
                          msg);
    }

    void StatusChanged(Status status) override
    {
        switch (status) {
            case Status::kOk: {
                if (auto track_alias = GetTrackAlias(); track_alias.has_value()) {
                    QUICR_LOGGER_INFO(qclient_vars::logger, "Track alias: {0} is ready to read", track_alias.value());
                }
            } break;

            case Status::kError: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Fetch failed");
                break;
            }
            case Status::kDoneByFin: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Fetch completed");
                break;
            }

            case Status::kDoneByReset: {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Fetch failed");
                break;
            }
            default:
                break;
        }
    }
};

/**
 * @brief MoQ client callbacks
 * @details Implementation of the client-mode session callbacks used by the MoQ Client
 */
class MyClient : public quicr::Session::ClientCallbacks
{
    MyClient() = default;

  public:
    struct AnnounceTrack
    {
        quicr::FullTrackName full_track_name;
        std::shared_ptr<quicr::PublishTrackHandler> handler;
        bool start_sending{ false };
        bool started{ false };
    };

    static std::shared_ptr<MyClient> Create() { return std::shared_ptr<MyClient>(new MyClient()); }

    void ArmAnnounce(quicr::TrackNamespace track_namespace,
                     std::shared_ptr<quicr::Session> session,
                     std::atomic_bool& stop,
                     std::vector<AnnounceTrack> tracks)
    {
        std::lock_guard lock(announce_mutex_);
        announce_namespace_ = std::move(track_namespace);
        announce_session_ = std::move(session);
        announce_stop_ = &stop;
        announce_tracks_ = std::move(tracks);
        announce_closed_ = false;
        announce_armed_ = true;
    }

    void FinishAnnounce()
    {
        std::vector<std::thread> threads;
        {
            std::unique_lock lock(announce_mutex_);
            announce_armed_ = false;
            announce_closed_ = true;
            announce_cv_.wait(lock, [&] { return announce_in_flight_ == 0; });
            threads.swap(announce_threads_);
        }

        for (auto& thread : threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    // -- quicr::Session::Callbacks (base, used in client mode) ---------------------------------

    void StatusChanged([[maybe_unused]] const std::shared_ptr<quicr::Session>& session,
                       quicr::Session::Status status) override
    {
        switch (status) {
            case quicr::Session::Status::kReady:
                QUICR_LOGGER_INFO(qclient_vars::logger, "Connection ready");
                break;
            case quicr::Session::Status::kConnecting:
                break;
            case quicr::Session::Status::kPendingPeerSetup:
                QUICR_LOGGER_INFO(qclient_vars::logger, "Connection connected and now pending peer setup");
                break;
            default:
                QUICR_LOGGER_INFO(qclient_vars::logger, "Connection failed {0}", static_cast<int>(status));
                break;
        }
    }

    // -- quicr::Session::ClientCallbacks -------------------------------------------------------

    quicr::Expected<void, quicr::Error<quicr::ErrorCode>> SetupReceived(
      [[maybe_unused]] const std::shared_ptr<quicr::Session>& session,
      const quicr::SetupAttributes& setup_attributes) override
    {
        QUICR_LOGGER_INFO(qclient_vars::logger, "Setup received from '{}'", setup_attributes.endpoint_id);
        return {};
    }

    quicr::Reply<quicr::SubscribeResponse, quicr::RequestErrorCode> SubscribeReceived(
      const std::shared_ptr<quicr::Session>& session,
      std::uint64_t request_id,
      const quicr::FullTrackName& track_full_name,
      [[maybe_unused]] const quicr::SubscribeAttributes& subscribe_attributes) override
    {
        const auto accept = [] {
            quicr::SubscribeResponse response;
            // Zero means the subscription does not expire.
            response.expires = std::chrono::milliseconds(0);
            response.track_properties.Add(quicr::messages::ExtensionType::kDefaultPublisherPriority, 1);
            response.track_properties.Add(quicr::messages::ExtensionType::kDynamicGroups, true);
            return response;
        };

        std::shared_ptr<quicr::PublishTrackHandler> handler;
        std::shared_ptr<quicr::Session> publish_session;
        std::atomic_bool* stop = nullptr;
        bool start_sending = false;
        bool already_started = false;

        {
            std::lock_guard lock(announce_mutex_);
            if (!announce_armed_) {
                QUICR_LOGGER_INFO(qclient_vars::logger,
                                  "Received subscribe for a track that is not currently published: {}",
                                  track_full_name.NameStr());
                return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(quicr::RequestErrorCode::kDoesNotExist,
                                                                                "Track does not exist");
            }

            if (track_full_name.name_space != announce_namespace_) {
                QUICR_LOGGER_INFO(qclient_vars::logger,
                                  "Subscribe for {} does not match --pub_namespace, track does not exist",
                                  track_full_name.NamespaceStr());
                return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(quicr::RequestErrorCode::kDoesNotExist,
                                                                                "Track does not exist");
            }

            auto track_it =
              std::find_if(announce_tracks_.begin(), announce_tracks_.end(), [&](const AnnounceTrack& track) {
                  return track.full_track_name.name == track_full_name.name;
              });
            if (track_it == announce_tracks_.end()) {
                QUICR_LOGGER_INFO(qclient_vars::logger,
                                  "Subscribe for {} does not match --pub_name, track does not exist",
                                  track_full_name.NameStr());
                return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(quicr::RequestErrorCode::kDoesNotExist,
                                                                                "Track does not exist");
            }

            if (track_it->started) {
                handler = track_it->handler;
                already_started = true;
            } else {
                track_it->started = true;
                handler = track_it->handler;
                start_sending = track_it->start_sending;
                stop = announce_stop_;
                publish_session = announce_session_;
                ++announce_in_flight_;
            }
        }

        if (already_started) {
            try {
                const auto connection = session->GetDefaultConnection();
                if (!connection) {
                    throw std::runtime_error("Session has no connection");
                }
                session->BindPublisherTrack(connection->GetID(), request_id, handler, false);
            } catch (const std::exception& e) {
                QUICR_LOGGER_ERROR(qclient_vars::logger, "Failed to publish track for subscribe: {}", e.what());
                return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(quicr::RequestErrorCode::kInternalError,
                                                                                std::string(e.what()));
            }
            return accept();
        }

        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Subscribe matched namespace {} name {}, publishing track",
                          track_full_name.NamespaceStr(),
                          track_full_name.NameStr());

        try {
            // Answer this subscribe. PublishTrack() would open a new PUBLISH, which the peer rejects
            // and whose stream close marks the handler finished before any objects are sent.
            const auto connection = session->GetDefaultConnection();
            if (!connection) {
                throw std::runtime_error("Session has no connection");
            }
            session->BindPublisherTrack(connection->GetID(), request_id, handler, false);
        } catch (const std::exception& e) {
            {
                std::lock_guard lock(announce_mutex_);
                for (auto& track : announce_tracks_) {
                    if (track.handler == handler) {
                        track.started = false;
                    }
                }
                --announce_in_flight_;
                announce_cv_.notify_all();
            }
            QUICR_LOGGER_ERROR(qclient_vars::logger, "Failed to publish track for subscribe: {}", e.what());
            return quicr::Unexpected<quicr::Error<quicr::RequestErrorCode>>(quicr::RequestErrorCode::kInternalError,
                                                                            std::string(e.what()));
        }

        bool closed = false;
        {
            std::lock_guard lock(announce_mutex_);
            --announce_in_flight_;
            closed = announce_closed_;
            if (!closed && start_sending && stop != nullptr) {
                announce_threads_.emplace_back([publish_session, handler, stop] {
                    PublishWithHandler(publish_session, handler, *stop);
                    publish_session->UnpublishTrack(handler);
                    std::this_thread::sleep_for(100ms);
                    stop->store(true, std::memory_order_release);
                });
            }
            announce_cv_.notify_all();
        }

        if (closed) {
            publish_session->UnpublishTrack(handler);
        }

        return accept();
    }

    quicr::Reply<void, quicr::PublishNamespaceErrorCode> PublishNamespaceReceived(
      [[maybe_unused]] const std::shared_ptr<quicr::Session>& session,
      const quicr::TrackNamespace& track_namespace,
      [[maybe_unused]] const quicr::PublishNamespaceAttributes& publish_namespace_attributes) override
    {
        auto th = quicr::TrackHash({ track_namespace, {} });
        QUICR_LOGGER_INFO(qclient_vars::logger, "Received announce for namespace_hash: {}", th.track_namespace_hash);
        return {};
    }

    quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> PublishReceived(
      [[maybe_unused]] const std::shared_ptr<quicr::Session>& session,
      std::uint64_t request_id,
      const quicr::PublishAttributes& publish_attributes,
      std::weak_ptr<quicr::SubscribeNamespaceHandler> ns_handler) override
    {
        auto th = quicr::TrackHash(publish_attributes.track_full_name);
        QUICR_LOGGER_INFO(
          qclient_vars::logger,
          "Received PUBLISH from relay for track namespace_hash: {} name_hash: {} track_hash: {} request_id: {} ns: {}",
          th.track_namespace_hash,
          th.track_name_hash,
          th.track_fullname_hash,
          request_id,
          ns_handler.lock() ? true : false);

        // Accept the PUBLISH.
        auto handler =
          std::make_shared<MySubscribeTrackHandler>(publish_attributes.track_full_name, std::nullopt, true);
        return quicr::PublishResponse{ {}, std::move(handler) };
    }

    quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> StandaloneFetchReceived(
      const std::shared_ptr<quicr::Session>& session,
      std::uint64_t request_id,
      const quicr::FullTrackName& track_full_name,
      const quicr::StandaloneFetchAttributes& attributes) override
    {
        return FetchReceived(session,
                             request_id,
                             track_full_name,
                             attributes.priority,
                             attributes.group_order,
                             attributes.start_location,
                             attributes.end_location);
    }

    quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> JoiningFetchReceived(
      const std::shared_ptr<quicr::Session>& session,
      std::uint64_t request_id,
      const quicr::FullTrackName& track_full_name,
      const quicr::JoiningFetchAttributes& attributes) override
    {
        uint64_t joining_start = 0;

        if (attributes.relative) {
            if (const auto largest = GetLargestAvailable(track_full_name)) {
                if (largest->group > attributes.joining_start)
                    joining_start = largest->group - attributes.joining_start;
            }
        } else {
            joining_start = attributes.joining_start;
        }

        return FetchReceived(session,
                             request_id,
                             track_full_name,
                             attributes.priority,
                             attributes.group_order,
                             { joining_start, 0 },
                             { joining_start, std::nullopt });
    }

    void FetchCancelReceived([[maybe_unused]] const std::shared_ptr<quicr::Session>& session,
                             std::uint64_t request_id) override
    {
        QUICR_LOGGER_INFO(qclient_vars::logger, "Fetch cancelled for request_id: {}", request_id);
    }

    quicr::Reply<quicr::TrackStatusResponse, quicr::RequestErrorCode> TrackStatusReceived(
      [[maybe_unused]] const std::shared_ptr<quicr::Session>& session,
      const quicr::FullTrackName& track_full_name) override
    {
        const auto largest_location = GetLargestAvailable(track_full_name);
        QUICR_LOGGER_INFO(qclient_vars::logger, "Track status requested track: {}", track_full_name.NameStr());

        return quicr::TrackStatusResponse{
            .largest_location = largest_location,
        };
    }

  private:
    std::optional<quicr::messages::Location> GetLargestAvailable(const quicr::FullTrackName& track_full_name)
    {
        std::optional<quicr::messages::Location> largest_location = std::nullopt;
        auto th = quicr::TrackHash(track_full_name);

        auto cache_entry_it = qclient_vars::cache.find(th.track_fullname_hash);
        if (cache_entry_it != qclient_vars::cache.end()) {
            auto& [_, cache] = *cache_entry_it;
            if (const auto& latest_group = cache.Last(); latest_group && !latest_group->empty()) {
                const auto& latest_object = std::prev(latest_group->end());
                largest_location = { latest_object->headers.group_id, latest_object->headers.object_id };
            }
        }

        return largest_location;
    }

    quicr::Expected<const quicr::FetchResponse, quicr::Error<quicr::FetchErrorCode>> FetchReceived(
      const std::shared_ptr<quicr::Session>& session,
      uint64_t request_id,
      const quicr::FullTrackName& track_full_name,
      std::uint8_t priority,
      std::optional<quicr::messages::GroupOrder> group_order,
      quicr::messages::Location start,
      quicr::messages::FetchEndLocation end)
    {
        auto th = quicr::TrackHash(track_full_name);

        auto cache_entry_it = qclient_vars::cache.find(th.track_fullname_hash);
        if (cache_entry_it == qclient_vars::cache.end()) {
            // TODO: This changes to send an empty object instead of REQUEST_ERROR
            return quicr::Unexpected<quicr::Error<quicr::FetchErrorCode>>(quicr::FetchErrorCode::kNoObjects,
                                                                          "No objects available for fetch");
        }

        auto& cache = cache_entry_it->second;

        std::optional<quicr::messages::Location> largest_location = std::nullopt;
        if (const auto& latest_group = cache.Last(); latest_group && !latest_group->empty()) {
            const auto& latest_object = *std::prev(latest_group->end());
            largest_location = { latest_object.headers.group_id, latest_object.headers.object_id };
        }

        if (!largest_location.has_value()) {
            return quicr::Unexpected<quicr::Error<quicr::FetchErrorCode>>(quicr::FetchErrorCode::kNoObjects,
                                                                          "No objects available for fetch");
        }

        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Fetch received request id: {} largest group: {} object: {}",
                          request_id,
                          largest_location->group,
                          largest_location->object);

        if (start.group > end.group || largest_location->group < start.group) {
            return quicr::Unexpected<quicr::Error<quicr::FetchErrorCode>>(quicr::FetchErrorCode::kInvalidRange,
                                                                          "Requested fetch range is invalid");
        }

        auto cache_entries = cache.Get(start.group, end.group);
        if (cache_entries.empty()) {
            return quicr::Unexpected<quicr::Error<quicr::FetchErrorCode>>(quicr::FetchErrorCode::kInvalidRange,
                                                                          "No cached objects in requested range");
        }

        const auto resolved_group_order = group_order.value_or(quicr::messages::GroupOrder::kAscending);

        // TODO: Adjust the TTL
        auto pub_fetch_h =
          quicr::PublishFetchHandler::Create(track_full_name, priority, request_id, resolved_group_order, 50000);
        session->BindFetchTrack(pub_fetch_h);

        std::thread retrieve_cache_thread([session, pub_fetch_h, cache_entries = std::move(cache_entries), start, end] {
            defer(session->UnbindFetchTrack(pub_fetch_h));

            for (const auto& entry : cache_entries) {
                for (const auto& object : *entry) {
                    // When intra-group, skip any objects prior to start.
                    if (start.group == end.group && object.headers.group_id == start.group &&
                        object.headers.object_id < start.object) {
                        continue;
                    }

                    // Are we done?
                    if (end.object.has_value() && object.headers.group_id == end.group &&
                        object.headers.object_id > *end.object) {
                        return;
                    }

                    QUICR_LOGGER_DEBUG(qclient_vars::logger,
                                       "Fetch sending group: {} object: {}",
                                       object.headers.group_id,
                                       object.headers.object_id);

                    pub_fetch_h->PublishObject(object.headers, object.data);
                }
            }
        });

        retrieve_cache_thread.detach();

        return quicr::FetchResponse{ largest_location, resolved_group_order };
    }

    std::mutex announce_mutex_;
    std::condition_variable announce_cv_;
    bool announce_armed_{ false };
    bool announce_closed_{ false };
    int announce_in_flight_{ 0 };
    quicr::TrackNamespace announce_namespace_;
    std::shared_ptr<quicr::Session> announce_session_;
    std::atomic_bool* announce_stop_{ nullptr };
    std::vector<AnnounceTrack> announce_tracks_;
    std::vector<std::thread> announce_threads_;
};

class MySubscribeNamespaceHandler : public quicr::SubscribeNamespaceHandler
{
    using quicr::SubscribeNamespaceHandler::SubscribeNamespaceHandler;

  public:
    static auto Create(const quicr::TrackNamespace& prefix, Mode mode)
    {
        return std::shared_ptr<MySubscribeNamespaceHandler>(new MySubscribeNamespaceHandler(prefix, mode));
    }
};

class MyPublisherNamespaceHandler : public quicr::PublishNamespaceHandler
{
    using quicr::PublishNamespaceHandler::PublishNamespaceHandler;

  public:
    static std::shared_ptr<MyPublisherNamespaceHandler> Create(const quicr::TrackNamespace& prefix)
    {
        return std::shared_ptr<MyPublisherNamespaceHandler>(new MyPublisherNamespaceHandler(prefix));
    }
};

/*===========================================================================*/
// Publisher Thread to perform publishing
/*===========================================================================*/

void
PublishWithHandler(const std::shared_ptr<quicr::Session>& session,
                   const std::shared_ptr<quicr::PublishTrackHandler> track_handler,
                   std::atomic_bool& stop)
{
    QUICR_LOGGER_INFO(qclient_vars::logger, "Started publisher track");

    const auto& full_track_name = track_handler->GetFullTrackName();

    // A matching announce subscribe publishes the track before this loop starts.
    bool published_track = track_handler->GetRequestId().has_value();
    bool sending{ false };
    uint64_t group_id{ 0 };
    uint64_t object_id{ 0 };
    uint64_t subgroup_id{ 0 };

    while (not stop.load(std::memory_order_acquire)) {
        if ((!published_track) && (session->GetStatus() == quicr::Session::Status::kReady)) {
            QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track ");
            session->PublishTrack(track_handler);
            published_track = true;
        }

        switch (track_handler->GetStatus()) {
            case MyPublishTrackHandler::Status::kOk:
                break;
            case MyPublishTrackHandler::Status::kNewGroupRequested:
                if (object_id) {
                    track_handler->EndSubgroup(group_id, subgroup_id);
                    group_id++;
                    object_id = 0;
                    subgroup_id = 0;
                }
                QUICR_LOGGER_INFO(qclient_vars::logger, "New Group Requested: Now using group {0}", group_id);

                break;
            case MyPublishTrackHandler::Status::kSubscriptionUpdated:
                QUICR_LOGGER_INFO(qclient_vars::logger, "subscribe updated");
                break;
            case MyPublishTrackHandler::Status::kNoSubscribers:
                // Start a new group when a subscriber joins
                if (object_id) {
                    track_handler->EndSubgroup(group_id, subgroup_id);
                    group_id++;
                    object_id = 0;
                    subgroup_id = 0;
                }
                [[fallthrough]];
            default:
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
        }

        if (!sending) {
            QUICR_LOGGER_INFO(qclient_vars::logger,
                              "--------------------------------------------------------------------------");

            if (qclient_vars::publish_clock) {
                QUICR_LOGGER_INFO(qclient_vars::logger, " Publishing clock timestamp every second");
            } else if (!qclient_vars::watch_path.has_value()) {
                QUICR_LOGGER_INFO(qclient_vars::logger, " Type message and press enter to send");
                QUICR_LOGGER_INFO(qclient_vars::logger,
                                  " Send EOF to stop input (Ctrl+D on macOS/Linux; Ctrl+Z then Enter on Windows)");
            }

            QUICR_LOGGER_INFO(qclient_vars::logger,
                              "--------------------------------------------------------------------------");
            sending = true;
        }

        if (qclient_vars::watch_path.has_value()) {
            const auto& watch_path = *qclient_vars::watch_path;
            const auto interval = qclient_vars::watch_interval_ms;
            constexpr auto poll_tick = std::chrono::milliseconds(100);

            auto last_write = std::filesystem::last_write_time(watch_path);
            auto last_publish = std::chrono::steady_clock::time_point{};

            while (not stop.load(std::memory_order_acquire)) {
                if (!track_handler->CanPublish()) {
                    std::this_thread::sleep_for(poll_tick);
                    continue;
                }

                bool should_publish = false;
                auto now = std::chrono::steady_clock::now();

                auto current_write = std::filesystem::last_write_time(watch_path);
                if (current_write != last_write) {
                    last_write = current_write;
                    should_publish = true;
                }

                if (now - last_publish >= interval) {
                    should_publish = true;
                }

                if (!should_publish) {
                    std::this_thread::sleep_for(poll_tick);
                    continue;
                }

                std::ifstream file(watch_path, std::ios::binary);
                if (!file) {
                    QUICR_LOGGER_WARN(qclient_vars::logger, "Failed to read watch file: {}", watch_path.string());
                    std::this_thread::sleep_for(poll_tick);
                    continue;
                }
                std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

                group_id = static_cast<uint64_t>(
                  std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count());
                object_id = 0;
                subgroup_id = 0;

                QUICR_LOGGER_INFO(qclient_vars::logger,
                                  "Publishing file {} ({} bytes) group_id: {}",
                                  watch_path.string(),
                                  data.size(),
                                  group_id);

                quicr::ObjectHeaders obj_headers = { group_id,
                                                     object_id,
                                                     subgroup_id,
                                                     data.size(),
                                                     quicr::ObjectStatus::kAvailable,
                                                     track_handler->GetPublisherPriority() /*priority*/,
                                                     3000 /* ttl */,
                                                     std::nullopt,
                                                     std::nullopt,
                                                     std::nullopt };

                try {
                    if (track_handler->CanPublish()) {
                        auto status = track_handler->PublishObject(
                          obj_headers, { reinterpret_cast<uint8_t*>(data.data()), data.size() });
                        if (status != decltype(status)::kOk) {
                            QUICR_LOGGER_WARN(
                              qclient_vars::logger, "PublishObject returned status={}", static_cast<int>(status));
                        }
                    }
                } catch (const std::exception& e) {
                    QUICR_LOGGER_ERROR(qclient_vars::logger, "Exception publishing watch file: {}", e.what());
                }

                last_publish = now;
            }

            break;
        }

        if (object_id && object_id % 15 == 0) { // Set new group
            track_handler->EndSubgroup(group_id, subgroup_id);
            object_id = 0;
            subgroup_id = 0;
            group_id++;
        }

        if (qclient_vars::add_gaps && group_id && group_id % 4 == 0) {
            group_id += 1;
        }

        if (qclient_vars::add_gaps && object_id && object_id % 8 == 0) {
            object_id += 2;
        }

        std::string msg;
        if (qclient_vars::publish_clock) {
            std::this_thread::sleep_for(std::chrono::milliseconds(999));
            msg = quicr::example::GetTimeStr();
            QUICR_LOGGER_INFO(qclient_vars::logger,
                              "Pri: {0} Group:{1} Object:{2}, Msg:{3}",
                              track_handler->GetPublishObjectPriority(),
                              group_id,
                              object_id,
                              msg);
        } else { // stdin
            if (!std::getline(std::cin, msg)) {
                break;
            }

            QUICR_LOGGER_INFO(qclient_vars::logger, "Send message: {0}", msg);
        }

        quicr::ObjectHeaders obj_headers = { group_id,
                                             object_id++,
                                             subgroup_id,
                                             msg.size(),
                                             quicr::ObjectStatus::kAvailable,
                                             track_handler->GetPublisherPriority() /*priority*/,
                                             3000 /* ttl */,
                                             std::nullopt,
                                             std::nullopt,
                                             std::nullopt };

        try {
            if (track_handler->CanPublish()) {
                auto status =
                  track_handler->PublishObject(obj_headers, { reinterpret_cast<uint8_t*>(msg.data()), msg.size() });

                if (status == decltype(status)::kPaused) {
                    QUICR_LOGGER_INFO(qclient_vars::logger, "Publish is paused");
                } else if (status == decltype(status)::kNoSubscribers) {
                    QUICR_LOGGER_INFO(qclient_vars::logger, "Publish has no subscribers");
                } else if (status != decltype(status)::kOk) {
                    throw std::runtime_error("PublishObject returned status=" +
                                             std::to_string(static_cast<int>(status)));
                }
            }
        } catch (const std::exception& e) {
            QUICR_LOGGER_ERROR(qclient_vars::logger, "Caught exception trying to publish. (error={})", e.what());
        }
    }

    QUICR_LOGGER_INFO(qclient_vars::logger, "Publisher done track");
}

bool
WaitForNamespaceOk(const std::shared_ptr<MyPublisherNamespaceHandler>& ns_handler, const std::atomic_bool& stop)
{
    while (!stop.load(std::memory_order_acquire)) {
        switch (ns_handler->GetStatus()) {
            case MyPublisherNamespaceHandler::Status::kOk:
                return true;
            case MyPublisherNamespaceHandler::Status::kPublishNotAuthorized:
            case MyPublisherNamespaceHandler::Status::kError:
            case MyPublisherNamespaceHandler::Status::kNotConnected:
                QUICR_LOGGER_ERROR(qclient_vars::logger,
                                   "Publish namespace failed with status {}",
                                   static_cast<int>(ns_handler->GetStatus()));
                return false;
            default:
                break;
        }
        std::this_thread::sleep_for(100ms);
    }

    return false;
}

void
DoPublisher(const std::string prefix_str,
            const std::vector<std::string>& names,
            const std::shared_ptr<quicr::Session>& session,
            const std::shared_ptr<MyClient>& client,
            bool use_announce,
            std::atomic_bool& stop)
{
    using namespace std::chrono_literals;

    defer({ stop.store(true, std::memory_order_release); });

    if (!use_announce) {
        quicr::FullTrackName full_track_name = quicr::example::MakeFullTrackName(prefix_str, names.front());
        auto track_handler = MyPublishTrackHandler::Create(full_track_name, quicr::TrackMode::kStream, 200, 3000);
        track_handler->SetPublisherPriority(qclient_vars::publisher_priority);
        track_handler->SetPublishObjectPriority(qclient_vars::publisher_priority);

        if (qclient_vars::track_alias.has_value()) {
            track_handler->SetTrackAlias(*qclient_vars::track_alias);
        }

        PublishWithHandler(session, track_handler, stop);

        session->UnpublishTrack(track_handler);
        std::this_thread::sleep_for(100ms);
        return;
    }

    const quicr::TrackNamespace prefix = quicr::example::MakeTrackNamespace(prefix_str);

    std::vector<MyClient::AnnounceTrack> tracks;
    tracks.reserve(names.size());
    for (const auto& name : names) {
        quicr::FullTrackName full_track_name = quicr::example::MakeFullTrackName(prefix_str, name);
        auto handler = MyPublishTrackHandler::Create(full_track_name, quicr::TrackMode::kStream, 200, 3000);
        handler->SetPublisherPriority(qclient_vars::publisher_priority);
        tracks.push_back(MyClient::AnnounceTrack{ std::move(full_track_name), handler, true });
    }

    client->ArmAnnounce(prefix, session, stop, std::move(tracks));
    defer({
        stop.store(true, std::memory_order_release);
        client->FinishAnnounce();
    });

    auto ns_handler = MyPublisherNamespaceHandler::Create(prefix);
    session->PublishNamespace(ns_handler);

    if (!WaitForNamespaceOk(ns_handler, stop)) {
        QUICR_LOGGER_ERROR(qclient_vars::logger, "Did not get Publish Namespace OK for prefix, exiting...");
        return;
    }

    std::string name_list;
    for (const auto& name : names) {
        if (!name_list.empty()) {
            name_list += ',';
        }
        name_list += name;
    }

    QUICR_LOGGER_INFO(qclient_vars::logger,
                      "Announced namespace {}, waiting for a subscribe that matches namespace {} name {}",
                      prefix_str,
                      prefix_str,
                      name_list);

    while (!stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(100ms);
    }

    client->FinishAnnounce();
    session->PublishNamespaceDone(ns_handler);
}

/*===========================================================================*/
// Subgroup/Stream Test Publisher Thread
/*===========================================================================*/

void
DoSubgroupTest(const quicr::FullTrackName& full_track_name,
               const std::shared_ptr<quicr::Session>& session,
               const std::shared_ptr<MyClient>& client,
               bool use_announce,
               std::atomic_bool& stop)
{
    auto track_handler = MyPublishTrackHandler::Create(
      full_track_name, quicr::TrackMode::kStream /*mode*/, 200 /*priority*/, 3000 /*ttl*/);
    track_handler->SetPublisherPriority(qclient_vars::publisher_priority);
    track_handler->SetPublishObjectPriority(qclient_vars::publisher_priority);

    if (qclient_vars::track_alias.has_value()) {
        track_handler->SetTrackAlias(*qclient_vars::track_alias);
    }

    QUICR_LOGGER_INFO(qclient_vars::logger, "Started subgroup/stream test publisher");

    defer({
        if (use_announce) {
            client->FinishAnnounce();
        }
    });

    std::shared_ptr<MyPublisherNamespaceHandler> announce_ns;
    if (use_announce) {
        announce_ns = MyPublisherNamespaceHandler::Create(full_track_name.name_space);
        client->ArmAnnounce(full_track_name.name_space,
                            session,
                            stop,
                            { MyClient::AnnounceTrack{ full_track_name, track_handler, false } });

        session->PublishNamespace(announce_ns);
        if (!WaitForNamespaceOk(announce_ns, stop)) {
            QUICR_LOGGER_ERROR(qclient_vars::logger, "Did not get Publish Namespace OK for prefix, exiting...");
            return;
        }

        QUICR_LOGGER_INFO(qclient_vars::logger, "Waiting for subscribe before publishing subgroup test track");
        while (!stop.load(std::memory_order_acquire) && !track_handler->GetRequestId().has_value()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!track_handler->GetRequestId().has_value()) {
            session->PublishNamespaceDone(announce_ns);
            return;
        }
    } else {
        // Wait for connection and publish track
        while (not stop.load(std::memory_order_acquire)) {
            if (session->GetStatus() == quicr::Session::Status::kReady) {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Publish track for subgroup test");
                session->PublishTrack(track_handler);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    // Wait for track handler to be ready
    while (not stop.load(std::memory_order_acquire)) {
        if (track_handler->GetStatus() == MyPublishTrackHandler::Status::kOk ||
            track_handler->GetStatus() == MyPublishTrackHandler::Status::kSubscriptionUpdated ||
            track_handler->GetStatus() == MyPublishTrackHandler::Status::kNewGroupRequested) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    QUICR_LOGGER_INFO(qclient_vars::logger,
                      "--------------------------------------------------------------------------");
    QUICR_LOGGER_INFO(qclient_vars::logger,
                      " Subgroup/Stream Test: {} groups, {} subgroups, {} messages/phase",
                      qclient_vars::subgroup_test_num_groups,
                      qclient_vars::subgroup_test_num_subgroups,
                      qclient_vars::subgroup_test_messages_per_phase);
    QUICR_LOGGER_INFO(qclient_vars::logger, " Test will repeat until stopped (Ctrl+C)");
    QUICR_LOGGER_INFO(qclient_vars::logger,
                      "--------------------------------------------------------------------------");

    const std::size_t num_groups = qclient_vars::subgroup_test_num_groups;
    const std::size_t num_subgroups = qclient_vars::subgroup_test_num_subgroups;
    const std::size_t messages_per_phase = qclient_vars::subgroup_test_messages_per_phase;

    // Helper to publish an object
    auto publish_object = [&](uint64_t group_id,
                              uint64_t subgroup_id,
                              uint64_t object_id,
                              bool end_of_subgroup = false,
                              bool end_of_group = false) {
        std::string timestamp = quicr::example::GetTimeStr();
        std::string msg = "G" + std::to_string(group_id) + "S" + std::to_string(subgroup_id) + "O" +
                          std::to_string(object_id) + " " + timestamp;

        quicr::ObjectHeaders headers = { .group_id = group_id,
                                         .object_id = object_id,
                                         .subgroup_id = subgroup_id,
                                         .payload_length = msg.size(),
                                         .status = quicr::ObjectStatus::kAvailable,
                                         .priority = qclient_vars::publisher_priority,
                                         .ttl = 3000,
                                         .track_mode = quicr::TrackMode::kStream,
                                         .extensions = std::nullopt,
                                         .immutable_extensions = std::nullopt };

        try {
            if (track_handler->CanPublish()) {
                auto status =
                  track_handler->PublishObject(headers, { reinterpret_cast<uint8_t*>(msg.data()), msg.size() });

                if (status == decltype(status)::kOk) {
                    QUICR_LOGGER_INFO(qclient_vars::logger,
                                      "Published: group={} subgroup={} object={} end_subgroup={} end_group={}",
                                      group_id,
                                      subgroup_id,
                                      object_id,
                                      end_of_subgroup,
                                      end_of_group);
                } else if (status == decltype(status)::kNoSubscribers) {
                    QUICR_LOGGER_WARN(
                      qclient_vars::logger, "No subscribers for group={} subgroup={}", group_id, subgroup_id);
                } else {
                    QUICR_LOGGER_ERROR(qclient_vars::logger, "Publish failed with status={}", static_cast<int>(status));
                }
            }
        } catch (const std::exception& e) {
            QUICR_LOGGER_ERROR(qclient_vars::logger, "Exception publishing: {}", e.what());
        }
    };

    uint64_t iteration = 0;
    uint64_t base_group_id = 0;

    // Repeat the test until stopped
    while (!stop) {
        iteration++;
        QUICR_LOGGER_INFO(qclient_vars::logger, "========== Starting Test Iteration {} ==========", iteration);

        // Track object IDs per group+subgroup (reset each iteration)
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

        // Track which subgroups are still active per group (reset each iteration)
        std::map<uint64_t, std::set<uint64_t>> active_subgroups;
        for (uint64_t group = 0; group < num_groups; ++group) {
            for (uint64_t subgroup = 0; subgroup < num_subgroups; ++subgroup) {
                active_subgroups[group].insert(subgroup);
            }
        }

        // Run through phases: close one subgroup per phase (from lowest to highest)
        for (std::size_t phase = 0; phase < num_subgroups && !stop; ++phase) {
            uint64_t subgroup_to_close = phase;

            // TODO(tievens): See if this is needed or if it is a hangover from a previous iteration.
            [[maybe_unused]] bool is_last_subgroup = (phase == num_subgroups - 1);

            QUICR_LOGGER_INFO(qclient_vars::logger, "=== Iteration {} Phase {} ===", iteration, phase + 1);
            QUICR_LOGGER_INFO(qclient_vars::logger,
                              "Publishing {} messages to {} active subgroups per group",
                              messages_per_phase,
                              num_subgroups - phase);

            // Publish messages_per_phase messages to all active subgroups
            for (std::size_t msg = 0; msg < messages_per_phase && !stop; ++msg) {
                bool is_last_in_phase = (msg == messages_per_phase - 1);

                for (uint64_t group = 0; group < num_groups; ++group) {
                    uint64_t actual_group_id = base_group_id + group;
                    for (uint64_t subgroup : active_subgroups[group]) {
                        if (is_last_in_phase && (subgroup == subgroup_to_close)) {
                            track_handler->EndSubgroup(group, subgroup, true);
                        }

                        publish_object(actual_group_id, subgroup, get_next_obj_id(group, subgroup));
                    }
                }

                std::this_thread::sleep_for(qclient_vars::subgroup_test_interval_ms);
            }

            // Remove closed subgroup from active set
            for (uint64_t group = 0; group < num_groups; ++group) {
                active_subgroups[group].erase(subgroup_to_close);
            }

            QUICR_LOGGER_INFO(qclient_vars::logger,
                              "Closed subgroup {} in all groups. {} subgroups remain.",
                              subgroup_to_close,
                              active_subgroups[0].size());
        }

        // Calculate and report totals for this iteration
        std::size_t total_messages = 0;
        for (uint64_t subgroup = 0; subgroup < num_subgroups; ++subgroup) {
            std::size_t messages_for_subgroup = messages_per_phase * (subgroup + 1);
            total_messages += messages_for_subgroup * num_groups;
        }

        QUICR_LOGGER_INFO(qclient_vars::logger, "=== Iteration {} Complete ===", iteration);
        QUICR_LOGGER_INFO(qclient_vars::logger, "Messages published this iteration: {}", total_messages);
        QUICR_LOGGER_INFO(qclient_vars::logger, "Groups used: {} - {}", base_group_id, base_group_id + num_groups - 1);

        // Move to next set of group IDs for next iteration
        base_group_id += num_groups;

        // Brief pause between iterations
        QUICR_LOGGER_INFO(qclient_vars::logger, "Pausing before next iteration...");
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }

    // Wait a bit for any remaining data to be sent
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    session->UnpublishTrack(track_handler);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    if (announce_ns) {
        session->PublishNamespaceDone(announce_ns);
    }

    QUICR_LOGGER_INFO(qclient_vars::logger, "Subgroup test publisher done after {} iterations", iteration);
}

/*===========================================================================*/
// Subscriber thread to perform subscribe
/*===========================================================================*/

void
DoSubscriber(const quicr::FullTrackName& full_track_name,
             const std::shared_ptr<quicr::Session>& session,
             const std::atomic_bool& stop,
             const std::optional<std::uint64_t> join_fetch,
             const bool absolute)
{
    typedef quicr::SubscribeTrackHandler::JoiningFetch Fetch;
    const auto joining_fetch = join_fetch.has_value()
                                 ? Fetch{ 128, quicr::messages::GroupOrder::kAscending, {}, *join_fetch, absolute }
                                 : std::optional<Fetch>(std::nullopt);
    const auto track_handler = std::make_shared<MySubscribeTrackHandler>(full_track_name, joining_fetch);
    track_handler->SetSubscriberPriority(qclient_vars::subscriber_priority);

    QUICR_LOGGER_INFO(qclient_vars::logger, "Started subscriber");

    bool subscribe_track{ false };

    while (not stop.load(std::memory_order_acquire)) {
        if ((!subscribe_track) && (session->GetStatus() == quicr::Session::Status::kReady)) {
            QUICR_LOGGER_INFO(qclient_vars::logger, "Subscribing to track");
            session->SubscribeTrack(track_handler);
            subscribe_track = true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    session->UnsubscribeTrack(track_handler);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    QUICR_LOGGER_INFO(qclient_vars::logger, "Subscriber done track");
}

/*===========================================================================*/
// Fetch thread to perform fetch
/*===========================================================================*/

void
DoFetch(const quicr::FullTrackName& full_track_name,
        const quicr::messages::Location& start_location,
        const quicr::messages::FetchEndLocation& end_location,
        const std::shared_ptr<quicr::Session>& session,
        std::atomic_bool& stop)
{
    defer({ stop.store(true, std::memory_order_release); });

    auto track_handler = MyFetchTrackHandler::Create(full_track_name, start_location, end_location);

    QUICR_LOGGER_INFO(qclient_vars::logger,
                      "Started fetch start: {}.{} end: {}.{}",
                      start_location.group,
                      start_location.object,
                      end_location.group,
                      end_location.object.has_value() ? std::to_string(end_location.object.value()) : "to_end");

    bool fetch_track{ false };

    while (not stop.load(std::memory_order_acquire)) {
        if ((!fetch_track) && (session->GetStatus() == quicr::Session::Status::kReady)) {
            QUICR_LOGGER_INFO(qclient_vars::logger, "Fetching track");
            session->FetchTrack(track_handler);
            fetch_track = true;
        }

        if (track_handler->GetStatus() == quicr::FetchTrackHandler::Status::kPendingResponse) {
            // do nothing...
        } else if (!fetch_track || (track_handler->GetStatus() != quicr::FetchTrackHandler::Status::kOk)) {
            QUICR_LOGGER_DEBUG(qclient_vars::logger,
                               "GetStatus() != quicr::FetchTrackHandler::Status::kOk {}",
                               (int)track_handler->GetStatus());
            break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    session->CancelFetchTrack(track_handler);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

/*===========================================================================*/
// Main program
/*===========================================================================*/

quicr::ClientConfig
InitConfig(cxxopts::ParseResult& cli_opts, bool& enable_pub, bool& enable_sub, bool& enable_fetch, bool& use_announce)
{
    quicr::ClientConfig config;

    std::string qlog_path;
    if (cli_opts.count("qlog")) {
        qlog_path = cli_opts["qlog"].as<std::string>();
    }

    if (cli_opts.count("debug") && cli_opts["debug"].as<bool>() == true) {
        QUICR_LOGGER_INFO(qclient_vars::logger, "setting debug level");
        qclient_vars::logger->SetLevel(quicr::Logger::Level::Debug);
    }

    if (cli_opts.count("version") && cli_opts["version"].as<bool>() == true) {
        QUICR_LOGGER_INFO(qclient_vars::logger, "QuicR library version: {}", QUICR_VERSION);
        exit(0);
    }

    if (cli_opts.count("pub_namespace") && cli_opts.count("pub_name")) {
        enable_pub = true;
        const auto names = cli_opts["pub_name"].as<std::vector<std::string>>();
        std::string name_str;
        for (const auto& name : names) {
            name_str += name + ",";
        }

        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Publisher enabled using track namespace: {0} name: {1}",
                          cli_opts["pub_namespace"].as<std::string>(),
                          name_str);
    }

    if (cli_opts.count("use_announce")) {
        use_announce = true;
        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Publisher will announce the namespace and publish after a matching subscribe");
    }

    if (cli_opts.count("clock") && cli_opts["clock"].as<bool>() == true) {
        QUICR_LOGGER_INFO(qclient_vars::logger, "Running in clock publish mode");
        qclient_vars::publish_clock = true;
    }

    if (cli_opts.count("sub_namespace") && cli_opts.count("sub_name")) {
        enable_sub = true;
        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Subscriber enabled using track namespace: {0} name: {1}",
                          cli_opts["sub_namespace"].as<std::string>(),
                          cli_opts["sub_name"].as<std::string>());
    }

    if (cli_opts.count("fetch_namespace") && cli_opts.count("fetch_name")) {
        enable_fetch = true;
        QUICR_LOGGER_INFO(qclient_vars::logger,
                          "Subscriber enabled using track namespace: {0} name: {1}",
                          cli_opts["fetch_namespace"].as<std::string>(),
                          cli_opts["fetch_name"].as<std::string>());
    }

    if (cli_opts.count("track_alias")) {
        qclient_vars::track_alias = cli_opts["track_alias"].as<uint64_t>();
    }

    if (cli_opts.count("pub_priority")) {
        const auto priority = cli_opts["pub_priority"].as<std::uint64_t>();
        if (priority > 255) {
            QUICR_LOGGER_ERROR(qclient_vars::logger, "Publisher priority must be in the range 0-255");
            exit(EXIT_FAILURE);
        }
        qclient_vars::publisher_priority = static_cast<std::uint8_t>(priority);
        QUICR_LOGGER_INFO(qclient_vars::logger, "Publisher priority: {}", qclient_vars::publisher_priority);
    }

    if (cli_opts.count("sub_priority")) {
        const auto priority = cli_opts["sub_priority"].as<std::uint64_t>();
        if (priority > 255) {
            QUICR_LOGGER_ERROR(qclient_vars::logger, "Subscriber priority must be in the range 0-255");
            exit(EXIT_FAILURE);
        }
        qclient_vars::subscriber_priority = static_cast<std::uint8_t>(priority);
        QUICR_LOGGER_INFO(qclient_vars::logger, "Subscriber priority: {}", qclient_vars::subscriber_priority);
    }

    if (cli_opts.count("gaps") && cli_opts["gaps"].as<bool>() == true) {
        QUICR_LOGGER_INFO(qclient_vars::logger, "Adding gaps to group and objects");
        qclient_vars::add_gaps = true;
    }

    if (cli_opts.count("new_group")) {
        qclient_vars::new_group_request_id = cli_opts["new_group"].as<uint64_t>();
    }

    if (cli_opts.count("track_status")) {
        qclient_vars::req_track_status = true;
    }

    if (cli_opts.count("subgroup_test")) {
        qclient_vars::subgroup_test = true;
        qclient_vars::publish_clock = true; // Enable clock mode for timing
        QUICR_LOGGER_INFO(qclient_vars::logger, "Subgroup/stream test mode enabled");
    }

    if (cli_opts.count("subgroup_num_groups")) {
        qclient_vars::subgroup_test_num_groups = cli_opts["subgroup_num_groups"].as<uint64_t>();
    }

    if (cli_opts.count("subgroup_num_subgroups")) {
        qclient_vars::subgroup_test_num_subgroups = cli_opts["subgroup_num_subgroups"].as<uint64_t>();
    }

    if (cli_opts.count("subgroup_messages_per_phase")) {
        qclient_vars::subgroup_test_messages_per_phase = cli_opts["subgroup_messages_per_phase"].as<uint64_t>();
    }

    if (cli_opts.count("subgroup_interval_ms")) {
        qclient_vars::subgroup_test_interval_ms =
          std::chrono::milliseconds(cli_opts["subgroup_interval_ms"].as<uint64_t>());
    }

    if (cli_opts.count("cache_duration_ms")) {
        qclient_vars::cache_duration_ms = std::chrono::milliseconds(cli_opts["cache_duration_ms"].as<uint64_t>());
    }

    if (cli_opts.count("watch")) {
        qclient_vars::watch_path = cli_opts["watch"].as<std::string>();
        QUICR_LOGGER_INFO(qclient_vars::logger, "Watch mode enabled for file: {}", qclient_vars::watch_path->string());
    }

    if (cli_opts.count("watch_interval_ms")) {
        qclient_vars::watch_interval_ms = std::chrono::milliseconds(cli_opts["watch_interval_ms"].as<uint64_t>());
    }

    if (cli_opts.count("ssl_keylog") && cli_opts["ssl_keylog"].as<bool>() == true) {
        QUICR_LOGGER_INFO(qclient_vars::logger, "SSL Keylog enabled");
    }

    config.endpoint_id = cli_opts["endpoint_id"].as<std::string>();
    config.connect_uri = cli_opts["url"].as<std::string>();
    config.transport_config.debug = cli_opts["debug"].as<bool>();
    config.transport_config.ssl_keylog = cli_opts["ssl_keylog"].as<bool>();

    // Handle transport protocol override
    std::string transport_type = cli_opts["transport"].as<std::string>();
    if (transport_type == "webtransport") {
        // Convert URL scheme to https:// for WebTransport
        if (config.connect_uri.starts_with("moq://") || config.connect_uri.starts_with("moqt://")) {
            size_t scheme_end = config.connect_uri.find("://");
            if (scheme_end != std::string::npos) {
                config.connect_uri = "https://" + config.connect_uri.substr(scheme_end + 3);
                QUICR_LOGGER_INFO(qclient_vars::logger, "Using WebTransport with URL: {}", config.connect_uri);
            }
        } else if (!config.connect_uri.starts_with("https://")) {
            QUICR_LOGGER_WARN(qclient_vars::logger, "WebTransport requires https:// URL scheme");
        }
    } else if (transport_type == "quic" || transport_type == "qmux") {
        // Convert URL scheme to moq:// for native MoQ if needed
        if (config.connect_uri.starts_with("https://")) {
            size_t scheme_end = config.connect_uri.find("://");
            if (scheme_end != std::string::npos) {
                config.connect_uri = "moq://" + config.connect_uri.substr(scheme_end + 3);
                QUICR_LOGGER_INFO(qclient_vars::logger, "Using native MoQ with URL: {}", config.connect_uri);
            }
        }
        config.use_qmux = transport_type == "qmux";
    } else {
        QUICR_LOGGER_ERROR(
          qclient_vars::logger, "Invalid transport type: {}. Valid options: quic, webtransport, qmux", transport_type);
        exit(-1);
    }

    config.transport_config.time_queue_max_duration = 5000;
    config.transport_config.tls_cert_filename = "";
    config.transport_config.tls_key_filename = "";
    config.transport_config.quic_qlog_path = qlog_path;

    return config;
}

std::atomic_bool stop_threads{ false };
void
HandleSignal(int)
{
    stop_threads.store(true, std::memory_order_release);
}

int
main(int argc, char* argv[])
{
    int result_code = EXIT_SUCCESS;

    cxxopts::Options options(
      "moq-cli", std::string("MOQ testing and debugging client using QuicR Version: ") + std::string(QUICR_VERSION));

    // clang-format off
    options.set_width(75)
      .set_tab_expansion()
      .add_options()
        ("h,help", "Print help")
        ("d,debug", "Enable debugging") // a bool parameter
        ("v,version", "QuicR Version")                                        // a bool parameter
        ("r,url", "Relay URL", cxxopts::value<std::string>()->default_value("moq://localhost:1234"))
        ("e,endpoint_id", "This client endpoint ID", cxxopts::value<std::string>()->default_value("moq-cli"))
        ("q,qlog", "Enable qlog using path", cxxopts::value<std::string>())
        ("s,ssl_keylog", "Enable SSL Keylog for transport debugging")
        ("t,transport", "Session protocol: quic, webtransport, qmux", cxxopts::value<std::string>()->default_value("quic"));

    options.add_options("Publisher")
        ("use_announce",
         "Announce the namespace, then publish a track only after a matching subscribe",
         cxxopts::value<bool>())
        ("track_alias", "Track alias to use", cxxopts::value<uint64_t>())
        ("pub_namespace", "Track namespace", cxxopts::value<std::string>())
        ("pub_name", "Track name", cxxopts::value<std::vector<std::string>>())
        ("pub_priority", "Publisher priority (0-255)", cxxopts::value<std::uint64_t>()->default_value("200"))
        ("clock", "Publish clock timestamp every second instead of using STDIN chat")
        ("cache_duration_ms", "TTL of objects in the cache", cxxopts::value<std::uint64_t>()->default_value("50000"))
        ("gaps", "Add gaps to groups and objects")
        ("subgroup_test", "Run subgroup/stream test mode with multiple groups and subgroups")
        ("subgroup_num_groups", "Number of groups for subgroup test", cxxopts::value<std::uint64_t>()->default_value("2"))
        ("subgroup_num_subgroups", "Number of subgroups per group for subgroup test", cxxopts::value<std::uint64_t>()->default_value("3"))
        ("subgroup_messages_per_phase", "Messages per phase for subgroup test", cxxopts::value<std::uint64_t>()->default_value("10"))
        ("subgroup_interval_ms", "Interval between messages in subgroup test (ms)", cxxopts::value<std::uint64_t>()->default_value("100"))
        ("watch", "Watch a file and publish contents as objects", cxxopts::value<std::string>())
        ("watch_interval_ms", "Republish interval in ms for watch mode", cxxopts::value<std::uint64_t>()->default_value("5000"));

    options.add_options("Subscriber")
        ("sub_namespace", "Track namespace", cxxopts::value<std::string>())
        ("sub_name", "Track name", cxxopts::value<std::string>())
        ("sub_priority", "Subscriber priority (0-255)", cxxopts::value<std::uint64_t>()->default_value("129"))
        ("start_point", "Start point for Subscription - 0 for from the beginning, 1 from the latest object", cxxopts::value<uint64_t>())
        ("sub_announces", "Prefix namespace to subscribe announces to", cxxopts::value<std::string>())
        ("new_group", "Request new group on subscribe", cxxopts::value<uint64_t>()->default_value("0"))
        ("joining_fetch", "Subscribe with a joining fetch using this joining start", cxxopts::value<std::uint64_t>())
        ("absolute", "Joining fetch will be absolute not relative", cxxopts::value<bool>())
        ("track_status", "Request track status using sub_namespace and sub_name options", cxxopts::value<bool>());

    options.add_options("Fetcher")
        ("fetch_namespace", "Track namespace", cxxopts::value<std::string>())
        ("fetch_name", "Track name", cxxopts::value<std::string>())
        ("start_group", "Starting group ID", cxxopts::value<uint64_t>())
        ("end_group", "End Group ID", cxxopts::value<uint64_t>())
        ("start_object", "The starting object ID within the start group", cxxopts::value<uint64_t>())
        ("end_object", "The final object ID within the end group, or -1 to run to the end of the group", cxxopts::value<int64_t>()->default_value("-1"));

    // clang-format on

    auto result = options.parse(argc, argv);

    if (result.count("help")) {
        std::cout << options.help({ "", "Publisher", "Subscriber", "Fetcher" }) << std::endl;
        return EXIT_SUCCESS;
    }

    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);

    bool enable_pub{ false };
    bool enable_sub{ false };
    bool enable_fetch{ false };
    bool use_announce{ false };
    quicr::ClientConfig config = InitConfig(result, enable_pub, enable_sub, enable_fetch, use_announce);

    try {
        quicr::SessionManager session_mgr(qclient_vars::tick_service, qclient_vars::logger);

        auto client = MyClient::Create();
        auto w_session = session_mgr.AddTransport(config, client);

        auto session = w_session.lock();
        if (!session) {
            QUICR_LOGGER_ERROR(qclient_vars::logger, "Failed to connect, session is null");
            return EXIT_FAILURE;
        }

        const auto is_terminal_status = [](quicr::Session::Status status) {
            return status == quicr::Session::Status::kNotReady || status == quicr::Session::Status::kInternalError ||
                   status == quicr::Session::Status::kInvalidParams ||
                   status == quicr::Session::Status::kNotConnected ||
                   status == quicr::Session::Status::kFailedToConnect;
        };

        while (not stop_threads.load(std::memory_order_acquire)) {
            const auto status = session->GetStatus();
            if (status == quicr::Session::Status::kReady) {
                QUICR_LOGGER_INFO(qclient_vars::logger, "Connected to server");
                break;
            }

            if (is_terminal_status(status)) {
                QUICR_LOGGER_ERROR(qclient_vars::logger, "Connection failed with status {}", static_cast<int>(status));
                stop_threads.store(true, std::memory_order_release);
                break;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        std::thread pub_thread;
        std::thread sub_thread;
        std::thread fetch_thread;

        if (result.count("sub_announces")) {
            const auto& prefix_ns = quicr::example::MakeFullTrackName(result["sub_announces"].as<std::string>(), "");

            auto th = quicr::TrackHash(prefix_ns);

            QUICR_LOGGER_INFO(qclient_vars::logger,
                              "Sending subscribe announces for prefix '{}' namespace_hash: {}",
                              result["sub_announces"].as<std::string>(),
                              th.track_namespace_hash);

            session->SubscribeNamespace(MySubscribeNamespaceHandler::Create(
              prefix_ns.name_space, quicr::SubscribeNamespaceHandler::Mode::kTracks));
        }

        if (enable_pub) {
            if (qclient_vars::subgroup_test) {
                const auto& pub_track_name = quicr::example::MakeFullTrackName(
                  result["pub_namespace"].as<std::string>(), result["pub_name"].as<std::string>());
                pub_thread =
                  std::thread(DoSubgroupTest, pub_track_name, session, client, use_announce, std::ref(stop_threads));
            } else {
                pub_thread = std::thread(DoPublisher,
                                         result["pub_namespace"].as<std::string>(),
                                         result["pub_name"].as<std::vector<std::string>>(),
                                         session,
                                         client,
                                         use_announce,
                                         std::ref(stop_threads));
            }
        }
        if (enable_sub) {
            std::optional<std::uint64_t> joining_fetch;
            if (result.count("joining_fetch")) {
                joining_fetch = result["joining_fetch"].as<uint64_t>();
            }
            bool absolute = result.count("absolute") && result["absolute"].as<bool>();

            const auto& sub_track_name = quicr::example::MakeFullTrackName(result["sub_namespace"].as<std::string>(),
                                                                           result["sub_name"].as<std::string>());

            if (qclient_vars::req_track_status) {
                session->RequestTrackStatus(quicr::TrackStatusHandler::Create(sub_track_name));
            }

            sub_thread =
              std::thread(DoSubscriber, sub_track_name, session, std::ref(stop_threads), joining_fetch, absolute);
        }
        if (enable_fetch) {
            const auto& fetch_track_name = quicr::example::MakeFullTrackName(
              result["fetch_namespace"].as<std::string>(), result["fetch_name"].as<std::string>());

            const quicr::messages::Location start_location = { result["start_group"].as<uint64_t>(),
                                                               result["start_object"].as<uint64_t>() };

            const auto end_object = result["end_object"].as<int64_t>() >= 0
                                      ? std::optional(result["end_object"].as<int64_t>())
                                      : std::nullopt;
            const quicr::messages::FetchEndLocation end_location = { result["end_group"].as<uint64_t>(), end_object };

            fetch_thread =
              std::thread(DoFetch, fetch_track_name, start_location, end_location, session, std::ref(stop_threads));
        }

        while (not stop_threads.load(std::memory_order_acquire)) {
            const auto status = session->GetStatus();
            if (is_terminal_status(status)) {
                QUICR_LOGGER_ERROR(qclient_vars::logger, "Connection lost with status {}", static_cast<int>(status));
                stop_threads.store(true, std::memory_order_release);
                break;
            }

            std::this_thread::sleep_for(20ms);
        }

        QUICR_LOGGER_INFO(qclient_vars::logger, "Stopping threads...");

        if (pub_thread.joinable()) {
            pub_thread.join();
        }

        if (sub_thread.joinable()) {
            sub_thread.join();
        }

        if (fetch_thread.joinable()) {
            fetch_thread.join();
        }

        QUICR_LOGGER_INFO(qclient_vars::logger, "Client done");
    } catch (const std::invalid_argument& e) {
        std::cerr << "Invalid argument: " << e.what() << std::endl;
        result_code = EXIT_FAILURE;
    } catch (const std::exception& e) {
        std::cerr << "Unexpected exception: " << e.what() << std::endl;
        result_code = EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unexpected exception" << std::endl;
        result_code = EXIT_FAILURE;
    }

    QUICR_LOGGER_INFO(qclient_vars::logger, "Exit");

    return result_code;
}
