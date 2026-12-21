#pragma once

#include "edc_state_store.h"

#include <ftxui/component/event.hpp>

#include <string>
#include <unordered_map>
#include <vector>

namespace edc::keymap
{

enum class Scope
{
    Normal,
    Palette,
    History,
    Modal,
};

const char *ScopeName(Scope scope);
bool ParseScope(const std::string &name, Scope *out);

namespace action
{
constexpr const char *kSubmit = "submit";
constexpr const char *kStopTask = "stop_task";
constexpr const char *kSessionNext = "session.next";
constexpr const char *kSessionPrev = "session.prev";
constexpr const char *kSessionClose = "session.close";
}

std::string Normalize(const ::ftxui::Event &event);

::ftxui::Event FromChord(const std::string &chord);

class Keymap
{
  public:
    void LoadFromDefaults();

    void LoadFromStore();

    std::string Resolve(Scope scope, const std::string &chord) const;

    std::string ChordFor(Scope scope, const std::string &action) const;

    std::string DefaultChordFor(const std::string &action);

    bool IsStaleDefault(Scope scope, const std::string &chord) const;

    std::vector<std::string> Describe(Scope scope) const;

    bool empty() const
    {
        return bindings_.empty();
    }

  private:
    std::unordered_map<Scope, std::unordered_map<std::string, std::string>> bindings_;
    std::unordered_map<std::string, std::string> action_to_chord_;
    std::unordered_map<std::string, std::string> help_;

    static std::string Key(Scope scope, const std::string &s)
    {
        return std::string(ScopeName(scope)) + "|" + s;
    }
};

}
