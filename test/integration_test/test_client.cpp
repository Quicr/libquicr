// SPDX-FileCopyrightText: Copyright (c) 2025 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "test_client.h"

#include "quicr/handlers/publish_track_handler.h"
#include "quicr/handlers/subscribe_track_handler.h"
#include "quicr/session.h"

using namespace quicr;
using namespace quicr_test;

quicr::Expected<void, quicr::Error<quicr::ErrorCode>>
TestClient::SetupReceived([[maybe_unused]] const std::shared_ptr<Session>& session,
                          const SetupAttributes& setup_attributes)
{
    {
        std::lock_guard lock(status_mutex_);
        status_at_server_setup_ = session->GetStatus();
    }

    if (client_connected_) {
        client_connected_->set_value(setup_attributes);
    }

    return {};
}

quicr::Reply<void, quicr::PublishNamespaceErrorCode>
TestClient::PublishNamespaceReceived([[maybe_unused]] const std::shared_ptr<Session>& session,
                                     [[maybe_unused]] const TrackNamespace& track_namespace,
                                     [[maybe_unused]] const PublishNamespaceAttributes& publish_namespace_attributes)
{
    if (publish_namespace_received_) {
        publish_namespace_received_->set_value(track_namespace);
    }

    return {};
}

quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode>
TestClient::PublishReceived(const std::shared_ptr<Session>& session,
                            const quicr::RequestInfo& request,
                            const quicr::PublishAttributes& publish_attributes,
                            [[maybe_unused]] std::weak_ptr<SubscribeNamespaceHandler> ns_handler)
{
    auto sub_handler =
      SubscribeTrackHandler::Create(publish_attributes.track_full_name, publish_attributes.publisher_priority);
    session->BindSubscriberTrack(request, publish_attributes, sub_handler);
    last_publish_received_sub_handler_ = sub_handler;

    if (publish_received_) {
        publish_received_->set_value(publish_attributes.track_full_name);
    }

    return quicr::PublishResponse{};
}

quicr::Reply<quicr::SubscribeResponse, quicr::RequestErrorCode>
TestClient::SubscribeReceived(const std::shared_ptr<Session>& session,
                              const quicr::RequestInfo& request,
                              const quicr::FullTrackName& track_full_name,
                              const quicr::SubscribeAttributes& subscribe_attributes)
{
    auto pub_handler = PublishTrackHandler::Create(track_full_name,
                                                   TrackMode::kStream,
                                                   subscribe_attributes.priority,
                                                   subscribe_attributes.priority,
                                                   5000,
                                                   { 0, 0 });
    if (subscribe_track_alias_.has_value()) {
        pub_handler->SetTrackAlias(*subscribe_track_alias_);
    }
    session->BindPublisherTrack(request, pub_handler, false);

    if (subscribe_received_) {
        subscribe_received_->set_value(pub_handler);
        subscribe_received_.reset();
    }

    return quicr::SubscribeResponse{};
}
