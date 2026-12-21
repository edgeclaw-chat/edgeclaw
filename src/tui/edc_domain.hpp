#pragma once

#include "edc_task_snapshot.hpp"

#include <string>

namespace edc::domain
{

class SnapshotClaimPolicy
{
  public:
    virtual ~SnapshotClaimPolicy() = default;

    virtual bool Claims(const TaskSnapshot &snap, const std::string &displayed_session) const = 0;

    virtual bool WantsPull(const std::string &event_session, const std::string &reason,
                           const std::string &displayed_session) const = 0;

    static const SnapshotClaimPolicy &Default();
};

enum class OutputRoute
{
    Shown,
    Silent,
    OtherSession,
};

class OutputRoutingPolicy
{
  public:
    virtual ~OutputRoutingPolicy() = default;

    virtual OutputRoute Route(const std::string &session_id, bool from_active_task,
                              const std::string &displayed_session,
                              bool interface_feedback = false) const = 0;

    static const OutputRoutingPolicy &Default();
};

}
