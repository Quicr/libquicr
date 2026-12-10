// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/utilities/format.h"

#include <memory>
#include <source_location>
#include <string_view>

namespace quicr {

#ifndef QUICR_ACTIVE_LOG_LEVEL
#ifdef NDEBUG
#define QUICR_ACTIVE_LOG_LEVEL QUICR_LOG_INFO
#else
#define QUICR_ACTIVE_LOG_LEVEL QUICR_LOG_DEBUG
#endif
#endif

#undef QUICR_LOG_TRACE
#undef QUICR_LOG_DEBUG
#undef QUICR_LOG_INFO
#undef QUICR_LOG_WARN
#undef QUICR_LOG_ERROR
#undef QUICR_LOG_CRITICAL
#undef QUICR_LOG_OFF

#define QUICR_LOG_TRACE 0
#define QUICR_LOG_DEBUG 1
#define QUICR_LOG_INFO 2
#define QUICR_LOG_WARN 3
#define QUICR_LOG_ERROR 4
#define QUICR_LOG_CRITICAL 5
#define QUICR_LOG_OFF 6

    /// @brief Abstract sink for libquicr diagnostic messages.
    class Logger
    {
      public:
        /// @brief Log severity in increasing order.
        class Level
        {
            using level_t = unsigned char;

            explicit constexpr Level(level_t level) noexcept
              : level_(level)
            {
            }

          public:
            static const Level Trace;    ///< Fine-grained execution tracing.
            static const Level Debug;    ///< Diagnostic information for debugging.
            static const Level Info;     ///< Normal operational information.
            static const Level Warn;     ///< A recoverable or potentially harmful condition.
            static const Level Error;    ///< An operation failed.
            static const Level Critical; ///< A severe failure requiring immediate attention.
            static const Level Off;      ///< Disable logging.

            constexpr Level() noexcept = default;
            constexpr Level(const Level&) noexcept = default;
            constexpr Level(Level&&) noexcept = default;
            constexpr Level& operator=(const Level&) noexcept = default;
            constexpr Level& operator=(Level&&) noexcept = default;

            constexpr auto operator<=>(const Level&) const noexcept = default;

            constexpr operator level_t() const noexcept { return level_; }

            constexpr operator const char*() const noexcept;

          private:
            level_t level_ : 3 = QUICR_ACTIVE_LOG_LEVEL;
        };

        static_assert(sizeof(Level) == 1);

        /// @brief Destroy the logger.
        virtual ~Logger() = default;

        /**
         * @brief Set the minimum severity emitted by this logger.
         *
         * @param max_level Severity threshold, or `Level::Off` to suppress all messages.
         */
        virtual void SetLevel(Level max_level) = 0;

        /**
         * @brief Emit an already formatted message.
         *
         * @param level Message severity.
         * @param msg Message text; implementations must not retain the view after returning.
         * @param location Source location associated with the logging call.
         */
        virtual void Log(Level level,
                         std::string_view msg,
                         std::source_location location = std::source_location::current()) = 0;

        /**
         * @brief Determine whether a message severity is enabled at compile time.
         *
         * @param level Severity to test.
         * @return `true` when the active compile-time level permits the message.
         */
        virtual bool ShouldLog(Level level) const noexcept;

        /**
         * @brief Format and emit a message if its severity is enabled.
         *
         * @details Formatting failures derived from `std::exception` are converted to an error log.
         *
         * @tparam Args Types of the formatting arguments.
         * @param location Source location associated with the logging call.
         * @param level Message severity.
         * @param msg Format string, or message text when no arguments are supplied.
         * @param args Arguments interpolated into @p msg.
         */
        template<typename... Args>
        void Log(std::source_location location,
                 Level level,
                 std::conditional_t<sizeof...(Args) == 0, std::string_view, std_or_fmt::format_string<Args...>> msg,
                 Args&&... args)
        try {
            if (!ShouldLog(level)) {
                return;
            }

            if constexpr (sizeof...(Args) == 0) {
                Log(level, msg, location);
            } else {
                Log(level, std_or_fmt::vformat(msg.get(), std_or_fmt::make_format_args(args...)), location);
            }
        } catch (const std::exception& e) {
            Log(Level::Error,
                std_or_fmt::format("log failed to format (error={})", std::string_view(e.what())),
                location);
        }
    };

    inline constexpr Logger::Level Logger::Level::Trace(QUICR_LOG_TRACE);
    inline constexpr Logger::Level Logger::Level::Debug(QUICR_LOG_DEBUG);
    inline constexpr Logger::Level Logger::Level::Info(QUICR_LOG_INFO);
    inline constexpr Logger::Level Logger::Level::Warn(QUICR_LOG_WARN);
    inline constexpr Logger::Level Logger::Level::Error(QUICR_LOG_ERROR);
    inline constexpr Logger::Level Logger::Level::Critical(QUICR_LOG_CRITICAL);
    inline constexpr Logger::Level Logger::Level::Off(QUICR_LOG_OFF);

    constexpr Logger::Level::operator const char*() const noexcept
    {
        switch (level_) {
            case Level::Trace:
                return "trace";
            case Level::Debug:
                return "debug";
            case Level::Info:
                return "info";
            case Level::Warn:
                return "warn";
            case Level::Error:
                return "error";
            case Level::Critical:
                return "critical";
            case Level::Off:
                return "off";
        }

        return "unknown";
    }

#define QUICR_LOGGER_LOG(logger, level, msg, ...)                                                                      \
    do {                                                                                                               \
        if (logger) {                                                                                                  \
            logger->Log(std::source_location::current(), level, msg __VA_OPT__(, ) __VA_ARGS__);                       \
        }                                                                                                              \
    } while (0)

#undef QUICR_LOGGER_TRACE
#if QUICR_ACTIVE_LOG_LEVEL <= QUICR_LOG_TRACE
#define QUICR_LOGGER_TRACE(logger, msg, ...)                                                                           \
    QUICR_LOGGER_LOG(logger, quicr::Logger::Level::Trace, msg __VA_OPT__(, ) __VA_ARGS__)
#else
#define QUICR_LOGGER_TRACE(logger, msg, ...)
#endif

#undef QUICR_LOGGER_DEBUG
#if QUICR_ACTIVE_LOG_LEVEL <= QUICR_LOG_DEBUG
#define QUICR_LOGGER_DEBUG(logger, msg, ...)                                                                           \
    QUICR_LOGGER_LOG(logger, quicr::Logger::Level::Debug, msg __VA_OPT__(, ) __VA_ARGS__)
#else
#define QUICR_LOGGER_DEBUG(logger, msg, ...)
#endif

#undef QUICR_LOGGER_INFO
#if QUICR_ACTIVE_LOG_LEVEL <= QUICR_LOG_INFO
#define QUICR_LOGGER_INFO(logger, msg, ...)                                                                            \
    QUICR_LOGGER_LOG(logger, quicr::Logger::Level::Info, msg __VA_OPT__(, ) __VA_ARGS__)
#else
#define QUICR_LOGGER_INFO(logger, msg, ...)
#endif

#undef QUICR_LOGGER_WARN
#if QUICR_ACTIVE_LOG_LEVEL <= QUICR_LOG_WARN
#define QUICR_LOGGER_WARN(logger, msg, ...)                                                                            \
    QUICR_LOGGER_LOG(logger, quicr::Logger::Level::Warn, msg __VA_OPT__(, ) __VA_ARGS__)
#else
#define QUICR_LOGGER_WARN(logger, msg, ...)
#endif

#undef QUICR_LOGGER_ERROR
#if QUICR_ACTIVE_LOG_LEVEL <= QUICR_LOG_ERROR
#define QUICR_LOGGER_ERROR(logger, msg, ...)                                                                           \
    QUICR_LOGGER_LOG(logger, quicr::Logger::Level::Error, msg __VA_OPT__(, ) __VA_ARGS__)
#else
#define QUICR_LOGGER_ERROR(logger, msg, ...)
#endif

#undef QUICR_LOGGER_CRITICAL
#if QUICR_ACTIVE_LOG_LEVEL <= QUICR_LOG_CRITICAL
#define QUICR_LOGGER_CRITICAL(logger, msg, ...)                                                                        \
    QUICR_LOGGER_LOG(logger, quicr::Logger::Level::Critical, msg __VA_OPT__(, ) __VA_ARGS__)
#else
#define QUICR_LOGGER_CRITICAL(logger, msg, ...)
#endif

}
