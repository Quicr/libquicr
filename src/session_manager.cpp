// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/session_manager.h"

#include "connect_uri.h"
#include "quicr/clock.h"
#include "quicr/log.h"
#include "quicr/session.h"
#include "quicr/transport.h"

#include <algorithm>
#include <set>

namespace quicr {
    void SessionManager::Callbacks::OnNewSession(const std::shared_ptr<Session>&) {}

    void SessionManager::Callbacks::OnSessionRemoved(const std::shared_ptr<Session>&) {}

    SessionManager::SessionManager(std::shared_ptr<Logger> logger)
      : SessionManager(std::make_shared<Callbacks>(), nullptr, std::move(logger))
    {
    }

    SessionManager::SessionManager(std::shared_ptr<Callbacks> callbacks, std::shared_ptr<Logger> logger)
      : SessionManager(std::move(callbacks), nullptr, std::move(logger))
    {
    }

    SessionManager::SessionManager(std::shared_ptr<Clock> clock, std::shared_ptr<Logger> logger)
      : SessionManager(std::make_shared<Callbacks>(), std::move(clock), std::move(logger))
    {
    }

    SessionManager::SessionManager(std::shared_ptr<Callbacks> callbacks,
                                   std::shared_ptr<Clock> clock,
                                   std::shared_ptr<Logger> logger)
      : callbacks_(std::move(callbacks))
      , clock_(std::move(clock))
      , logger_(std::move(logger))
    {
    }

    SessionManager::~SessionManager()
    {
        decltype(transports_) transports;
        decltype(retired_transports_) retired_transports;
        {
            std::lock_guard lock(mutex_);
            transports.swap(transports_);
            retired_transports.swap(retired_transports_);
        }

        for (const auto& [_, transport_sessions] : transports) {
            transport_sessions.transport->Shutdown();
        }
        for (const auto& transport : retired_transports) {
            transport->Shutdown();
        }
    }

    std::weak_ptr<Session> SessionManager::Connect(const ClientConfig& config,
                                                   std::shared_ptr<Session::ClientCallbacks> callbacks)
    {
        ShutdownRetiredTransports();

        TransportRemote relay;
        auto parse_result = detail::ParseConnectUri(config.connect_uri, config.use_qmux);
        if (!parse_result) {
            return {};
        }

        auto [address, port, protocol, path] = parse_result.value();
        relay.host_or_ip = address;
        relay.port = port;
        if (protocol == Connection::Protocol::kWebTransport) {
            relay.web_transport_options = WebTransportOptions{ .path = std::move(path) };
        }
        relay.qmux = config.use_qmux;

        auto clock = clock_ ? clock_ : Clock::Create(config.tick_service_sleep_delay_us);
        auto transport = Transport::MakeClientTransport(relay, config.transport_config, clock, logger_);
        const auto transport_id = reinterpret_cast<std::uintptr_t>(transport.get());

        transport->OnConnectionClosed = [this, transport_id](const auto& connection) {
            OnConnectionClosed(transport_id, connection, true);
        };

        std::unique_lock lock(mutex_);
        std::condition_variable cv;
        bool cancelled = false;
        std::shared_ptr<Session> created_session;

        transport->OnNewConnection = [&, clock = std::move(clock)](const auto& connection) {
            auto session = Session::Create(config, transport, connection, std::move(callbacks), clock, logger_);
            session->SetConnectionAddedCallback(
              [this, transport_id](const auto& added_connection, const auto& owning_session) {
                  std::lock_guard lock(mutex_);
                  transports_.at(transport_id).sessions[added_connection->GetID()] = owning_session;
              });
            connection->SetDelegate(session);

            {
                std::lock_guard _(mutex_);
                if (cancelled) {
                    connection->SetDelegate(nullptr);
                    return;
                }

                transports_.try_emplace(transport_id, TransportSessions{ .transport = transport, .sessions = {} });

                created_session = session;
                transports_.at(transport_id).sessions[connection->GetID()] = std::move(session);

                callbacks_->OnNewSession(created_session);
                cv.notify_all();
            }
        };

        auto connection = transport->Start();
        if (!connection || !cv.wait_for(lock,
                                        std::chrono::milliseconds(config.transport_config.idle_timeout_ms),
                                        [&created_session] { return created_session != nullptr; })) {
            cancelled = true;
            lock.unlock();
            transport->Shutdown();
            lock.lock();
            transports_.erase(transport_id);
            return {};
        }

        transport->OnNewConnection = nullptr;

        return created_session;
    }

    void SessionManager::AddListener(const ServerConfig& config, std::shared_ptr<Session::ServerCallbacks> callbacks)
    {
        ShutdownRetiredTransports();

        TransportRemote server;
        server.host_or_ip = config.server_bind_ip;
        server.port = config.server_port;
        server.web_transport_options = WebTransportOptions{ .path = "/relay" };

        auto clock = clock_ ? clock_ : Clock::Create(config.tick_service_sleep_delay_us);
        auto transport = Transport::MakeServerTransport(server, config.transport_config, clock, logger_);
        const auto transport_id = reinterpret_cast<std::uintptr_t>(transport.get());

        transport->OnNewConnection =
          [=, this, wtransport = std::weak_ptr(transport), callbacks = std::move(callbacks), clock = std::move(clock)](
            const auto& connection) {
              auto transport = wtransport.lock();
              auto session = Session::Create(config, transport, connection, callbacks, clock, logger_);
              session->SetConnectionAddedCallback(
                [this, transport_id](const auto& added_connection, const auto& owning_session) {
                    std::lock_guard lock(mutex_);
                    transports_.at(transport_id).sessions[added_connection->GetID()] = owning_session;
                });
              connection->SetDelegate(session);

              {
                  std::lock_guard<std::mutex> lock(mutex_);
                  transports_.at(transport_id).sessions[connection->GetID()] = session;
              }

              callbacks_->OnNewSession(session);
          };

        transport->OnConnectionClosed = [this, transport_id](const auto& connection) {
            OnConnectionClosed(transport_id, connection, false);
        };

        {
            std::lock_guard<std::mutex> lock(mutex_);
            transports_.try_emplace(transport_id, TransportSessions{ .transport = transport, .sessions = {} });
        }

        transport->Start();
    }

    std::vector<std::weak_ptr<Session>> SessionManager::GetSessions() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);

        std::set<std::weak_ptr<Session>, std::owner_less<std::weak_ptr<Session>>> sessions;
        for (const auto& [_, transport_sessions] : transports_) {
            for ([[maybe_unused]] const auto& [id, session] : transport_sessions.sessions) {
                sessions.insert(session);
            }
        }

        return { sessions.begin(), sessions.end() };
    }

    void SessionManager::OnConnectionClosed(const std::uint64_t transport_id,
                                            const std::shared_ptr<Connection>& connection,
                                            const bool remove_empty_transport)
    {
        connection->SetDelegate(nullptr);

        std::shared_ptr<Session> removed_session;
        bool session_has_other_connections = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);

            auto transport_it = transports_.find(transport_id);
            if (transport_it == transports_.end()) {
                return;
            }

            auto& sessions = transport_it->second.sessions;
            auto session_it = sessions.find(connection->GetID());
            if (session_it == sessions.end()) {
                QUICR_LOGGER_DEBUG(logger_,
                                   "Received Close for connection that has no associated session (conn_id={})",
                                   connection->GetID());
                return;
            }

            removed_session = session_it->second;
            sessions.erase(session_it);
            session_has_other_connections =
              std::ranges::any_of(sessions, [&](const auto& item) { return item.second == removed_session; });

            if (remove_empty_transport && sessions.empty()) {
                retired_transports_.push_back(std::move(transport_it->second.transport));
                transports_.erase(transport_it);
            }
        }

        if (!session_has_other_connections) {
            callbacks_->OnSessionRemoved(removed_session);
        }
    }

    void SessionManager::ShutdownRetiredTransports()
    {
        std::vector<std::shared_ptr<Transport>> transports;
        {
            std::lock_guard lock(mutex_);
            transports.swap(retired_transports_);
        }

        for (const auto& transport : transports) {
            transport->Shutdown();
        }
    }
}
