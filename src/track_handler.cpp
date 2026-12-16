// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/handlers/track_handler.h"
#include "auth_tokens.h"
#include "quicr/session.h"
#include "request.h"
#include "stream.h"

#include <stdexcept>
#include <utility>

namespace quicr {
    void TrackHandler::BindRequest(std::shared_ptr<Request> request)
    {
        if (!request) {
            throw std::invalid_argument("Request cannot be null.");
        }

        std::lock_guard lock(request_mutex_);
        if (!request_.expired()) {
            throw std::logic_error("Handler is already bound to a request.");
        }

        request_ = std::move(request);
    }

    void TrackHandler::UnbindRequest()
    {
        std::lock_guard lock(request_mutex_);
        request_.reset();
    }

    std::weak_ptr<Session> TrackHandler::GetSession() const
    {
        std::lock_guard lock(registration_mutex_);
        return registered_session_;
    }

    void TrackHandler::RegisterSession(const std::shared_ptr<Session>& session)
    {
        if (!session) {
            throw std::invalid_argument("Session cannot be null");
        }

        std::lock_guard lock(registration_mutex_);
        if (!registered_session_.expired()) {
            throw std::logic_error("Handler is already registered with a session");
        }

        registered_session_ = session;
    }

    void TrackHandler::UnregisterSession(const std::shared_ptr<Session>& session)
    {
        std::lock_guard lock(registration_mutex_);
        const auto current = registered_session_.lock();
        if (current && current != session) {
            throw std::logic_error("Handler is registered with another session");
        }

        registered_session_.reset();
    }

    std::shared_ptr<Request> TrackHandler::GetRequest() const
    {
        std::lock_guard lock(request_mutex_);
        return request_.lock();
    }

    std::optional<std::uint64_t> TrackHandler::GetRequestId() const noexcept
    {
        const auto request = GetRequest();
        return request ? std::optional{ request->request_id } : std::nullopt;
    }

    std::shared_ptr<Connection> TrackHandler::GetConnection() const
    {
        const auto request = GetRequest();
        const auto stream = request ? request->GetStream() : nullptr;
        return stream ? stream->GetConnection() : nullptr;
    }

    bool TrackHandler::IsRegistered() const
    {
        std::lock_guard lock(registration_mutex_);
        return !registered_session_.expired();
    }

    void TrackHandler::SetAuthTokens(std::vector<messages::AuthToken> auth_tokens)
    {
        if (!messages::AuthTokensAreUnique(auth_tokens)) {
            throw std::invalid_argument("Authorization tokens must be unique");
        }
        std::lock_guard _(auth_mutex_);
        auth_tokens_ = std::move(auth_tokens);
    }

    std::vector<messages::AuthToken> TrackHandler::GetAuthTokens() const
    {
        std::lock_guard _(auth_mutex_);
        return auth_tokens_;
    }

    void TrackHandler::RequestError(ErrorCode, std::string) {}
}
