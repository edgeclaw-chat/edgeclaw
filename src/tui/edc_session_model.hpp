#pragma once

#include <string>
#include <utility>
#include <vector>

namespace edc::model
{

struct SessionTab
{
    std::string id;
    std::string name;
    bool active = false;
    bool busy = false;
};

class SessionModel
{
  public:
    const std::string &displayed_id() const
    {
        return displayed_id_;
    }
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

    const std::vector<SessionTab> &tabs() const
    {
        return tabs_;
    }
    void set_tabs(std::vector<SessionTab> tabs)
    {
        tabs_ = std::move(tabs);
    }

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

}
