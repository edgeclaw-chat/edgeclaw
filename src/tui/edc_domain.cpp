#include "edc_domain.hpp"

namespace edc::domain
{

namespace
{

class PullOnDisplayedPolicy : public SnapshotClaimPolicy
{
  public:
    bool Claims(const TaskSnapshot &snap, const std::string &displayed_session) const override
    {
        if (snap.session_id.empty())
            return false;
        if (displayed_session.empty())
            return true;
        return displayed_session == snap.session_id;
    }

    bool WantsPull(const std::string &event_session, const std::string &reason,
                   const std::string &displayed_session) const override
    {
        if (event_session.empty())
            return false;
        if (reason == "active")
            return true;
        return event_session == displayed_session;
    }
};

class ForegroundOnlyRouting : public OutputRoutingPolicy
{
  public:
    OutputRoute Route(const std::string &session_id, bool from_active_task,
                      const std::string &displayed_session, bool interface_feedback) const override
    {
        if (interface_feedback || session_id.empty())
            return OutputRoute::Shown;
        if (session_id != displayed_session)
            return OutputRoute::OtherSession;
        return from_active_task ? OutputRoute::Shown : OutputRoute::Silent;
    }
};

}

const SnapshotClaimPolicy &SnapshotClaimPolicy::Default()
{
    static const PullOnDisplayedPolicy kInstance;
    return kInstance;
}

const OutputRoutingPolicy &OutputRoutingPolicy::Default()
{
    static const ForegroundOnlyRouting kInstance;
    return kInstance;
}

}
