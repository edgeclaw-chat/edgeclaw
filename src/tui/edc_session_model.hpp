#pragma once

#include <string>
#include <utility>
#include <vector>

namespace edc::model
{

// One open-session tab. Mirrors the {session_id,name,is_active} rows the scheduler sends.
struct SessionTab
{
    std::string id;
    std::string name;
    bool active = false;
    /* Whether any task in this session is currently running. Drives the status glyph on the
     * tab so a busy background session is visible at a glance. */
    bool busy = false;
};

// The frontend's "which session is being displayed" state.
//
// These three values (displayed session id / its bound workdir / its transcript
// path) used to be bare TUIWindow members read and written in several places
// (submit, footer, switch, transcript). They now live in a model, giving the
// displayed identity a single owner and letting the dispatcher read it to judge
// ownership.
class SessionModel
{
  public:
    const std::string &displayed_id() const
    {
        return displayed_id_;
    }
    // A session has been adopted (true after the first snapshot claim).
    bool adopted() const
    {
        return !displayed_id_.empty();
    }

    const std::string &workdir() const
    {
        return workdir_;
    }
    void set_workdir(std::string workdir)
    {
        workdir_ = std::move(workdir);
    }

    // The open-session tab strip (v23). Replaced wholesale from the scheduler's SESSION_TABS
    // reply; the active tab is also reflected in displayed_id().
    const std::vector<SessionTab> &tabs() const
    {
        return tabs_;
    }
    void set_tabs(std::vector<SessionTab> tabs)
    {
        tabs_ = std::move(tabs);
    }

    // Switch to another session. The old workdir is invalidated at once: rather
    // than show a known-wrong value, the caller falls back to the launch
    // directory until the next snapshot fills it.
    void Reset(std::string id)
    {
        displayed_id_ = std::move(id);
        workdir_.clear();
    }

  private:
    std::string displayed_id_;
    std::string workdir_;
    std::vector<SessionTab> tabs_;
};

} // namespace edc::model
