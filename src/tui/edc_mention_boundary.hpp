#pragma once

#include <cstddef>
#include <string>

namespace edc
{

/* Is the `@` at |at| a valid file-reference start? Two callers must agree on this: the
 * completion popup (CommandPalette::ParseMention) and the input token highlighter
 * (ScanTokens). Keeping it in one place stops the two from drifting.
 *
 * Valid starts:
 *   - line start                         `@…`
 *   - right after whitespace             `look @…`
 *   - first thing in a shell description `"@…`, `'@…`, `$'@…` (also with the `+` new-group
 *     sigil: `+"@…`). The lexer strips that surrounding quote before the mention pass, so
 *     the reference lands at the start of the payload and expands; completion must open and
 *     the highlighter must colour it.
 *
 * Not starts:
 *   - inside a word (`foo@bar`, `中文@sr`) -- emails/decorators/pasted code
 *   - after a mid-line quote (`look "@…`) -- that quote is ordinary text, and an `@` after
 *     it does not reach the front of the payload
 *   - after `!` (local shell) -- its payload goes to the OS shell, not the mention pass
 */
inline bool mention_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

inline bool mention_at_shell_description_start(const std::string &content, size_t at)
{
    if (at == 0 || at >= content.size())
        return false;
    const char prev = content[at - 1];
    if (prev != '"' && prev != '\'')
        return false;
    if (at - 1 == 0)
        return true; /* "@… or '@… */
    const char before = content[at - 2];
    if (before == '+')
        return true; /* +"@… or +'@… (new-group sigil) */
    if (prev == '\'' && before == '$')
        return true; /* $'@… or +$'@… (ANSI-C quote form) */
    return false;
}

inline bool mention_is_start(const std::string &content, size_t at)
{
    if (at >= content.size() || content[at] != '@')
        return false;
    if (at == 0 || mention_is_space(content[at - 1]))
        return true;
    return mention_at_shell_description_start(content, at);
}

} // namespace edc
