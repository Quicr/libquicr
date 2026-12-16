// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include <quicr/log.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>

class IOLogger final : public quicr::Logger
{
  public:
    IOLogger(std::string_view name)
      : name_(name)
    {
    }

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
                       "[{}] [{}] [{}] [{}:{}] {}",
                       quicr::format("{:%F %T}",
                                     std::chrono::floor<std::chrono::microseconds>(std::chrono::system_clock::now())),
                       name_,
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

    std::string name_;

    Level min_level_;
};
