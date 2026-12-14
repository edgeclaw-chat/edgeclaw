// Regression for the dialog-afterimage / scroll-duplicate bug in
// App::Internal::Draw (ftxui-diff-render.patch).
//
// The incremental path clears the screen before Render(); the full path used to
// clear only AFTER the frame. A full repaint (the periodic safety tick) landing
// on the previous incremental frame's still-populated cells re-emitted glyphs
// the new tree never painted -- a closed dialog's text, or a line that scrolled
// away, stayed on screen.
//
// Unlike test_diff_render.cpp (which tests DiffToString in isolation), this
// test drives the REAL patched App::Draw() through a headless Loop and captures
// its stdout. It is non-vacuous: with the pre-render Clear removed, the full
// repaint re-emits the stale glyphs (verified: 72 'Z' bytes vs 36 when fixed).
#include "ftxui/component/app.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/component/loop.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#if !defined(_WIN32)
#include <unistd.h> // pipe/dup2/read -- POSIX only; Windows skips this capture test
#endif

using namespace ftxui;

namespace {

#if !defined(_WIN32)
// Redirect fd 1 (where ftxui writes frames) to a pipe for the whole test, so
// we can inspect the exact bytes Draw emitted.
class CaptureStdout {
  public:
    CaptureStdout() {
        std::fflush(nullptr);
        if (pipe(m_pipe) != 0) {
            m_ok = false;
            return;
        }
        m_saved = dup(1);
        dup2(m_pipe[1], 1);
    }
    ~CaptureStdout() {
        Restore();
        if (m_pipe[0] >= 0)
            close(m_pipe[0]);
    }
    void Restore() {
        if (m_restored)
            return;
        m_restored = true;
        if (m_saved >= 0) {
            std::fflush(nullptr);
            dup2(m_saved, 1);
            close(m_saved);
            m_saved = -1;
        }
        if (m_pipe[1] >= 0) {
            close(m_pipe[1]); // let read() see EOF
            m_pipe[1] = -1;
        }
    }
    std::string Drain() {
        Restore();
        std::string out;
        char buf[4096];
        ssize_t n;
        while ((n = read(m_pipe[0], buf, sizeof buf)) > 0)
            out.append(buf, static_cast<size_t>(n));
        return out;
    }
    bool ok() const { return m_ok; }

  private:
    int m_pipe[2] = {-1, -1};
    int m_saved = -1;
    bool m_ok = true;
    bool m_restored = false;
};
#endif // !_WIN32

std::string Repeat(char c, int n) {
    return std::string(static_cast<size_t>(n), c);
}

int CountByte(const std::string& s, unsigned char b) {
    int n = 0;
    for (unsigned char c : s)
        n += (c == b);
    return n;
}

} // namespace

int main() {
#if defined(_WIN32)
    // Capturing ftxui's stdout frames needs pipe()/dup2(), which MSVC lacks.
    // The Linux Test/ASan/Coverage jobs run the real assertion; here we only
    // need this target to compile and link on Windows.
    std::printf("skip: stdout-capture regression test is POSIX-only\n");
    return 0;
#else
    Terminal::SetColorSupport(Terminal::TrueColor);
    Terminal::SetFallbackSize({12, 3});

    constexpr int kWidth = 12;
    constexpr int kRows = 3;

    // phase 0: a panel full of 'Z' (an open dialog / a line before scrolling).
    // phase 1: the base tree paints a background but NO characters, like the
    //          app behind a closed modal.
    int phase = 0;
    auto component = Renderer([&phase] {
        if (phase == 0) {
            Elements rows;
            for (int y = 0; y < kRows; ++y)
                rows.push_back(text(Repeat('Z', kWidth)));
            return vbox(std::move(rows));
        }
        return text("") | bgcolor(Color::Blue) | flex;
    });

    CaptureStdout cap;
    if (!cap.ok()) {
        std::printf("FAIL: could not capture stdout\n");
        return 1;
    }

    {
        App app = App::FixedSize(kWidth, kRows);
        Loop loop(&app, component);

        // Frame 1 (full, first frame): emits the 'Z' panel (36 glyphs).
        app.PostEvent(Event::Custom);
        loop.RunOnce();
        // Frame 2 (incremental, within 5s): panel again, no change -> no bytes;
        // leaves 'Z' cells in the screen grid (incremental path has no end clear).
        app.PostEvent(Event::Custom);
        loop.RunOnce();

        // Close the dialog and wait past kFullRepaintInterval so the next frame
        // is a FULL repaint -- the exact situation that produced the afterimage.
        phase = 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(5200));
        // Frame 3 (FULL tick): renders the characterless base tree. A correct
        // Draw clears before rendering, so no 'Z' is emitted this frame.
        app.PostEvent(Event::Custom);
        loop.RunOnce();
    } // Loop dtor -> PostMain (its output also captured, contains no 'Z')

    const std::string out = cap.Drain();
    const int expected = kWidth * kRows; // only frame 1 should carry Z's
    const int stale = CountByte(out, 'Z') - expected;
    if (stale != 0) {
        std::printf("FAIL: full repaint after an incremental frame re-emitted %d "
                    "stale glyph(s) (dialog afterimage / scroll duplicate)\n",
                    stale > 0 ? stale : -stale);
        return 1;
    }
    std::printf("ok: full repaint emitted no stale glyphs\n");
    return 0;
#endif // !_WIN32
}
