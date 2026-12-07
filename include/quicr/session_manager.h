// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/config.h"
#include "quicr/session.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace quicr {

    class Clock;
    class Connection;
    class Logger;
    class TrackHandler;

    /**
     * @brief Owns transports and sessions and routes generic track handlers to a session.
     *
     * @details The manager retains every server session until its connection closes. A client session is
     *      likewise retained internally; callers receive a weak reference. Destruction shuts down all transports.
     */
    class SessionManager
    {
      public:
        /**
         * @brief Notifications for sessions owned by a manager.
         *
         * @details Invoked on the corresponding transport's notification thread. Implementations must return
         *      promptly. Callbacks must not re-enter the same manager unless a specific operation permits it.
         */
        struct Callbacks
        {
            /// @brief Destroy the callback interface.
            virtual ~Callbacks() = default;

            /// @brief Notify that a new session was created.
            /// @param new_session Session retained by the manager for the lifetime of its connection.
            virtual void OnNewSession(const std::shared_ptr<Session>& new_session);

            /// @brief Notify immediately before a closed session is removed from the manager.
            /// @param session Session being removed; the callback may retain it if needed.
            virtual void OnSessionRemoved(const std::shared_ptr<Session>& session);
        };

      public:
        /// @brief Construct with default callbacks and an internally created tick service per transport.
        /// @param logger Optional logger shared by created transports and sessions.
        SessionManager(std::shared_ptr<Logger> logger = nullptr);

        /// @brief Construct with callbacks and an internally created tick service per transport.
        /// @param callbacks Callback receiver.
        /// @param logger Optional logger shared by created transports and sessions.
        /// @pre @p callbacks must not be null.
        SessionManager(std::shared_ptr<Callbacks> callbacks, std::shared_ptr<Logger> logger = nullptr);

        /// @brief Construct with default callbacks and a shared tick service.
        /// @param clock Clock service shared by created transports; null selects an internal clock service per
        /// transport.
        /// @param logger Optional logger shared by created transports and sessions.
        SessionManager(std::shared_ptr<Clock> clock, std::shared_ptr<Logger> logger = nullptr);

        /// @brief Construct with callbacks and a shared tick service.
        /// @param callbacks Callback receiver.
        /// @param clock Service shared by created transports; null selects an internal service per transport.
        /// @param logger Optional logger shared by created transports and sessions.
        /// @pre @p callbacks must not be null.
        SessionManager(std::shared_ptr<Callbacks> callbacks,
                       std::shared_ptr<Clock> clock,
                       std::shared_ptr<Logger> logger = nullptr);

        /// @brief Shut down all transports owned by the manager.
        ~SessionManager();

        /**
         * @brief Create a client transport and wait for its session to be established.
         *
         * @param config Client and transport configuration.
         * @param callbacks Session callbacks; null uses no application callbacks.
         * @return Weak reference to the manager-owned session, or an empty reference if the URI is invalid,
         *      transport startup fails, or no session appears before the configured idle timeout.
         */
        std::weak_ptr<Session> Connect(const ClientConfig& config,
                                       std::shared_ptr<Session::ClientCallbacks> callbacks = nullptr);

        /**
         * @brief Create and start a server transport.
         * @param config Server and transport configuration.
         * @param callbacks Callbacks shared by sessions accepted by this transport; null uses no session callbacks.
         *
         * @note Accepted sessions are reported asynchronously through `Callbacks::OnNewSession`.
         */
        void AddListener(const ServerConfig& config, std::shared_ptr<Session::ServerCallbacks> callbacks = nullptr);

        /**
         * @brief Returns a list of weak pointers to the currently stored sessions.
         *
         * @return A vector of weak pointers to the stored sessions.
         */
        std::vector<std::weak_ptr<Session>> GetSessions() const noexcept;

        [[deprecated("Use SessionManager::Connect instead")]] std::weak_ptr<Session> AddTransport(
          const ClientConfig& config,
          std::shared_ptr<Session::ClientCallbacks> callbacks = nullptr);
        [[deprecated("Use SessionManager::AddListener instead")]] void AddTransport(
          const ServerConfig& config,
          std::shared_ptr<Session::ServerCallbacks> callbacks = nullptr);

        [[deprecated("Use Session methods appropriate for the handler type")]]
        void AddHandler(const std::shared_ptr<Session>&, std::shared_ptr<TrackHandler>)
        {
            throw std::runtime_error("Unsupported");
        }

        [[deprecated("Use Session methods appropriate for the handler type")]]
        void RemoveHandler(const std::shared_ptr<Session>&, const std::shared_ptr<TrackHandler>&)
        {
            throw std::runtime_error("Unsupported");
        }

      private:
        void OnConnectionClosed(const std::shared_ptr<Connection>& connection);

      private:
        std::shared_ptr<Callbacks> callbacks_;

        std::shared_ptr<Clock> clock_;

        std::shared_ptr<Logger> logger_;

        mutable std::mutex mutex_;

        std::map<std::uint64_t, std::shared_ptr<Transport>> transports_;

        std::map<std::uint64_t, std::shared_ptr<Session>> sessions_;
    };

}
