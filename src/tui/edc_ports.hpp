#pragma once

#include "edc_style.hpp"

#include <chrono>
#include <memory>

namespace edc::port
{

class IClock
{
  public:
    using TimePoint = std::chrono::steady_clock::time_point;

    virtual ~IClock() = default;
    virtual TimePoint now() const = 0;
};

class SystemClock : public IClock
{
  public:
    TimePoint now() const override
    {
        return std::chrono::steady_clock::now();
    }

    static std::shared_ptr<const SystemClock> Shared();
};

class ITerminalInfo
{
  public:
    virtual ~ITerminalInfo() = default;
    virtual int width() const = 0;
};

class TerminalInfo : public ITerminalInfo
{
  public:
    int width() const override;

    static std::shared_ptr<const TerminalInfo> Shared();
};

}
