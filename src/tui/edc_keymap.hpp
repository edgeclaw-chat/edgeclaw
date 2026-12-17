#pragma once

// Keymap: canonical chord names + configurable action bindings (v24).
//
// The keymap turns a terminal event into a canonical, vim-style chord ("<C-PageDown>",
// "<A-1>", "<Esc>", "<CR>"), then looks up which action that chord is bound to in the
// current scope. Bindings come from the keybindings DB table (seeded with the built-in
// defaults); the user can rebind through /keymap set. Same (scope,chord) is unique in the DB,
// so one key can never silently shadow another within a scope -- the same key in different
// scopes (normal/palette/history) is intentional and mirrors vim's mode-scoped maps.
//
// Scope: normal | palette | history | modal. Modal events are owned by the dialog; the
// keymap registers them only for display/conflict purposes.
//
// This is pure logic over ftxui Events + the store projection: no TUIWindow dependency, so it
// is unit-testable without a terminal. The window asks Normalize() then Resolve(); window-level
// actions are executed by the window, input-class actions are forwarded to EdcInput's semantics.

#include "edc_state_store.h" /* struct edc_keybinding_row / defaults */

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

/* The action ids are stable strings (persisted as keybindings.action_id). They are declared in
 * the store's built-in default table; this header only names the ones the window executes. */
namespace action
{
constexpr const char *kSubmit = "submit";
constexpr const char *kStopTask = "stop_task";
constexpr const char *kHelp = "help";
constexpr const char *kSessionNext = "session.next";
constexpr const char *kSessionPrev = "session.prev";
constexpr const char *kSessionJumpPrefix = "session.jump_"; // + '1'..'9'
constexpr const char *kSessionNew = "session.new";
constexpr const char *kSessionClose = "session.close";
} // namespace action

/* Normalize a terminal event into a canonical chord. Returns "" when the event is not a
 * mappable key (printable characters, mouse, focus/paste control sequences, or an encoding we
 * do not recognise -- those are never guessed). */
std::string Normalize(const ::ftxui::Event &event);

/* Turn a canonical chord back into an ftxui Event, for forwarding a REBOUND input-class key
 * to EdcInput::OnEvent. Returns a default (empty) Event for unmappable chords. */
::ftxui::Event FromChord(const std::string &chord);

class Keymap
{
  public:
    /* Load only the built-in defaults (no DB). Pure, usable without a store. */
    void LoadFromDefaults();

    /* Build from the keybindings table. Defaults come from the store's built-in table; DB rows
     * override them (including enabled=0 = deliberately unbound). */
    void LoadFromStore();

    /* Which action is |chord| bound to in |scope|? Returns "" when unbound/disabled. */
    std::string Resolve(Scope scope, const std::string &chord) const;

    /* The chord currently bound to |action| in |scope|, or "" when unbound. */
    std::string ChordFor(Scope scope, const std::string &action) const;

    /* The built-in default chord for |action| (from the shared default table), or "" when the
     * action has no default. Used to translate a re-bound key back to its canonical event. */
    std::string DefaultChordFor(const std::string &action);

    /* Is |chord| a built-in default that its action has since been rebound away from? Such a key
     * must be swallowed so the old default no longer fires after a rebind. */
    bool IsStaleDefault(Scope scope, const std::string &chord) const;

    /* One help line per binding in |scope|: "<chord>  <help>". */
    std::vector<std::string> Describe(Scope scope) const;

    bool empty() const
    {
        return bindings_.empty();
    }

  private:
    // scope -> chord -> action id
    std::unordered_map<Scope, std::unordered_map<std::string, std::string>> bindings_;
    // scope+action -> chord (reverse lookup)
    std::unordered_map<std::string, std::string> action_to_chord_;
    // action id -> help text (from the built-in default table)
    std::unordered_map<std::string, std::string> help_;

    static std::string Key(Scope scope, const std::string &s)
    {
        return std::string(ScopeName(scope)) + "|" + s;
    }
};

} // namespace edc::keymap
