/* The set-up window of the release download: the first start of a port that
 * ships no game code. It looks like the game's own start screen (the same
 * fonts, colours, legends and controller navigation) and walks the player
 * through what the build needs -- an install folder, the build tools, their
 * dump and decrypted EBOOT.elf, the PS3 firmware -- then runs the build and
 * shows its progress, and ends on PLAY.
 *
 * It holds nothing of a game: which game it sets up comes from the launcher
 * script beside it (motorstorm-*.sh), which exports GAME_NAME, TITLE_ID,
 * EBOOT_SHA and the rest and does the work itself when the build starts
 * (ASSUME_YES=1 INSTALL_DIR=... GAME_DUMP=... EBOOT_ELF=...). The same source
 * serves both MotorStorm ports; SETUP_THEME picks the colours.
 *
 * Exit codes: 0 closed, 10 built (the script starts the game), 3 no window
 * could be opened (the script falls back to its terminal set-up).
 *
 * Testing: SETUP_PAGE=<0..6> starts on that page, SETUP_SHOT=<file.bmp>
 * saves a frame and exits, SETUP_AUTO=1 presses on by itself while each
 * page's checks pass (a full unattended run through the window). */
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"
#include <SDL.h>
#include <png.h>

#include <atomic>
#include <cerrno>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

/* ---- what the launcher told us ------------------------------------------- */
std::string env(const char* k, const char* def = "") { const char* v = getenv(k); return v && *v ? v : def; }
struct Game {
    std::string name, slug, title_id, region, sha, psarc, version, script, fonts, theme;
    std::string apt, pac, dnf, cmds, pcs, hdrs, prev_dir;
    int need_gb = 25;
} G;

/* ---- small helpers ------------------------------------------------------- */
bool is_dir(const std::string& p)  { struct stat st; return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
bool is_file(const std::string& p) { struct stat st; return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }
long long file_size(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 ? (long long)st.st_size : -1; }
std::string dirname_of(const std::string& p) { size_t s = p.find_last_of('/'); return s == std::string::npos ? "." : s == 0 ? "/" : p.substr(0, s); }
std::string basename_of(const std::string& p) { size_t s = p.find_last_of('/'); return s == std::string::npos ? p : p.substr(s + 1); }
std::string home() { return env("HOME", "/"); }
std::string tilde(const std::string& p)   /* /home/x/Games -> ~/Games, for showing */
{
    const std::string h = home();
    return p.compare(0, h.size(), h) == 0 && (p.size() == h.size() || p[h.size()] == '/') ? "~" + p.substr(h.size()) : p;
}
std::string untilde(std::string p)
{
    while (!p.empty() && (p.back() == ' ' || p.back() == '\n' || p.back() == '/')) p.pop_back();
    if (!p.empty() && p[0] == '~') p = home() + p.substr(1);
    return p;
}
bool on_path(const std::string& cmd)
{
    const std::string path = env("PATH", "/usr/bin:/bin");
    size_t a = 0;
    while (a <= path.size()) {
        size_t b = path.find(':', a); if (b == std::string::npos) b = path.size();
        const std::string f = path.substr(a, b - a) + "/" + cmd;
        if (access(f.c_str(), X_OK) == 0) return true;
        a = b + 1;
    }
    return false;
}
std::vector<std::string> words(const std::string& s)
{
    std::vector<std::string> v; std::string w;
    for (char c : s) { if (c == ' ' || c == '\t' || c == '\n' || c == '\\') { if (!w.empty()) v.push_back(w), w.clear(); } else w += c; }
    if (!w.empty()) v.push_back(w);
    return v;
}
std::string sh_quote(const std::string& t)
{
    std::string r = "'";
    for (char c : t) { if (c == '\'') r += "'\\''"; else r += c; }
    return r + "'";
}
int run_quiet(const std::string& cmd) { int r = system((cmd + " >/dev/null 2>&1").c_str()); return WIFEXITED(r) ? WEXITSTATUS(r) : -1; }
std::string strip_ansi(const std::string& s)
{
    std::string r; r.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\033') { while (i < s.size() && !((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= 'a' && s[i] <= 'z'))) i++; continue; }
        if (s[i] == '\r') continue;
        r += s[i];
    }
    return r;
}

/* ---- a child process whose output the window shows ----------------------- */
struct Proc {
    pid_t pid = -1;
    std::atomic<int> state{0};          /* 0 not started, 1 running, 2 ended */
    std::atomic<int> code{-1};
    std::mutex m;
    std::deque<std::string> lines;      /* the last lines, for the log box */
    std::string out;                    /* everything (small commands: a picked path) */
    std::vector<std::string> fresh;     /* lines not yet looked at by the page */
    std::thread th;
    ~Proc() { if (th.joinable()) th.detach(); }
};
/* `cmd` through bash, in its own process group, stdout and stderr together. */
std::shared_ptr<Proc> spawn(const std::string& cmd, const std::vector<std::string>& envs = {})
{
    auto p = std::make_shared<Proc>();
    int fd[2];
    if (pipe(fd) != 0) { p->state = 2; return p; }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        dup2(fd[1], 1); dup2(fd[1], 2); close(fd[0]); close(fd[1]);
        int nul = open("/dev/null", O_RDONLY); if (nul >= 0) { dup2(nul, 0); close(nul); }
        for (const auto& e : envs) putenv(strdup(e.c_str()));
        execl("/bin/bash", "bash", "-c", cmd.c_str(), (char*)nullptr);
        _exit(127);
    }
    close(fd[1]);
    p->pid = pid; p->state = 1;
    Proc* raw = p.get();
    p->th = std::thread([raw, fd0 = fd[0], pid, keep = p]() {
        std::string part; char buf[8192];
        for (;;) {
            ssize_t n = read(fd0, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            std::lock_guard<std::mutex> lk(raw->m);
            raw->out.append(buf, (size_t)n);
            if (raw->out.size() > (1u << 20)) raw->out.erase(0, raw->out.size() - (1u << 19));
            part.append(buf, (size_t)n);
            size_t nl;
            while ((nl = part.find('\n')) != std::string::npos) {
                std::string l = strip_ansi(part.substr(0, nl)); part.erase(0, nl + 1);
                raw->fresh.push_back(l);
                raw->lines.push_back(l);
                if (raw->lines.size() > 400) raw->lines.pop_front();
            }
        }
        close(fd0);
        int st = 0; waitpid(pid, &st, 0);
        std::lock_guard<std::mutex> lk(raw->m);
        if (!part.empty()) { std::string l = strip_ansi(part); raw->fresh.push_back(l); raw->lines.push_back(l); }
        raw->code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        raw->state = 2;
    });
    return p;
}
void stop(const std::shared_ptr<Proc>& p)
{
    if (p && p->state == 1 && p->pid > 0) { kill(-p->pid, SIGTERM); }
}
bool has_desktop() { return !env("DISPLAY").empty() || !env("WAYLAND_DISPLAY").empty(); }
std::shared_ptr<Proc> pick(bool folder, const std::string& title, const std::string& start)
{
    std::string s = start.empty() ? home() : start;
    if (is_dir(s) && s.back() != '/') s += '/';
    std::string cmd;
    if (on_path("zenity"))
        cmd = std::string("zenity --file-selection ") + (folder ? "--directory " : "") + "--title=" + sh_quote(title) +
              " --filename=" + sh_quote(s);
    else if (on_path("kdialog"))
        cmd = std::string("kdialog ") + (folder ? "--getexistingdirectory " : "--getopenfilename ") + sh_quote(s) +
              " --title " + sh_quote(title);
    else return nullptr;
    return spawn(cmd + " 2>/dev/null");
}

/* ---- the look: the game's start screen ----------------------------------- */
struct Theme { ImVec4 accent, bg_top, bg_bottom, window, frame, frame_h, frame_a, button, button_h, button_a, sep, text, dim; };
Theme T;
ImU32 col(const ImVec4& c, float a = -1.0f) { ImVec4 v = c; if (a >= 0) v.w = a; return ImGui::ColorConvertFloat4ToU32(v); }
void theme_pick()
{
    if (G.theme == "pacific") {        /* volcanic orange, as Pacific Rift's own menu */
        T = { {1.00f, 0.62f, 0.20f, 1}, {0.16f, 0.09f, 0.05f, 1}, {0.03f, 0.02f, 0.02f, 1}, {0.07f, 0.06f, 0.05f, 0.94f},
              {0.18f, 0.15f, 0.12f, 1}, {0.27f, 0.20f, 0.14f, 1}, {0.33f, 0.23f, 0.15f, 1},
              {0.24f, 0.18f, 0.13f, 1}, {0.55f, 0.32f, 0.12f, 1}, {0.72f, 0.40f, 0.12f, 1},
              {0.33f, 0.26f, 0.20f, 1}, {0.97f, 0.94f, 0.90f, 1}, {0.68f, 0.62f, 0.55f, 1} };
    } else {                           /* Apocalypse's blue */
        T = { {0.27f, 0.78f, 1.00f, 1}, {0.05f, 0.09f, 0.15f, 1}, {0.01f, 0.01f, 0.02f, 1}, {0.04f, 0.06f, 0.10f, 0.94f},
              {0.11f, 0.14f, 0.20f, 1}, {0.15f, 0.20f, 0.29f, 1}, {0.17f, 0.24f, 0.35f, 1},
              {0.13f, 0.18f, 0.27f, 1}, {0.18f, 0.40f, 0.55f, 1}, {0.20f, 0.52f, 0.72f, 1},
              {0.20f, 0.25f, 0.33f, 1}, {0.90f, 0.93f, 0.97f, 1}, {0.55f, 0.60f, 0.68f, 1} };
    }
}
void style()
{
    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle();
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 10.0f; s.FrameRounding = 6.0f; s.GrabRounding = 6.0f; s.PopupRounding = 6.0f;
    s.ChildRounding = 8.0f;
    s.WindowPadding = ImVec2(26, 22); s.FramePadding = ImVec2(12, 7);
    s.ItemSpacing = ImVec2(12, 11); s.WindowBorderSize = 0.0f; s.ChildBorderSize = 0.0f;
    s.ScrollbarSize = 10.0f;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = T.window;   c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0.28f);
    c[ImGuiCol_PopupBg] = ImVec4(T.window.x + 0.02f, T.window.y + 0.02f, T.window.z + 0.03f, 0.98f);
    c[ImGuiCol_FrameBg] = T.frame;     c[ImGuiCol_FrameBgHovered] = T.frame_h; c[ImGuiCol_FrameBgActive] = T.frame_a;
    c[ImGuiCol_Button] = T.button;     c[ImGuiCol_ButtonHovered] = T.button_h; c[ImGuiCol_ButtonActive] = T.button_a;
    c[ImGuiCol_Header] = T.button;     c[ImGuiCol_HeaderHovered] = T.button_h; c[ImGuiCol_HeaderActive] = T.button_a;
    c[ImGuiCol_CheckMark] = T.accent;  c[ImGuiCol_SliderGrab] = T.accent;    c[ImGuiCol_NavHighlight] = T.accent;
    c[ImGuiCol_PlotHistogram] = T.accent;
    c[ImGuiCol_Separator] = T.sep;     c[ImGuiCol_Text] = T.text;            c[ImGuiCol_TextDisabled] = T.dim;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.60f);
}

/* Inter, baked at the window's pixel size: 20 px per 1080 lines, the title
 * and the headings in Inter Display Black (as the game's menu). */
ImFont* g_body = nullptr; ImFont* g_title = nullptr; ImFont* g_head = nullptr;
float g_baked_px = 0.0f;
float font_px_for(float h) { float px = std::round(20.0f * h / 1080.0f); return px < 15.0f ? 15.0f : px; }
std::string font_file(const char* name)
{
    for (const std::string& d : { G.fonts, std::string("assets/fonts"), std::string("work/port/assets/fonts") }) {
        const std::string f = d + "/" + name;
        if (!d.empty() && is_file(f)) return f;
    }
    return "";
}
void bake_fonts(float px, float scale)
{
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    static const ImWchar ranges[] = { 0x0020, 0x00FF, 0x2013, 0x2014, 0x2018, 0x201D, 0x2022, 0x2022, 0x2026, 0x2026,
                                      0x2190, 0x2193, 0x2212, 0x2212, 0 };
    ImFontConfig fc; fc.OversampleH = 2; fc.OversampleV = 1; fc.PixelSnapH = false;
    const std::string body = font_file("Inter-Medium.otf"), black = font_file("InterDisplay-Black.otf");
    auto add = [&](const std::string& f, float size) -> ImFont* {
        if (!f.empty()) if (ImFont* ft = io.Fonts->AddFontFromFileTTF(f.c_str(), size * scale, &fc, ranges)) return ft;
        ImFontConfig d; d.SizePixels = size * scale; return io.Fonts->AddFontDefault(&d);
    };
    g_body = add(body, px);
    g_title = add(black.empty() ? body : black, px * 3.4f);
    g_head = add(black.empty() ? body : black, px * 1.75f);
    io.FontGlobalScale = 1.0f / scale;
    ImGui_ImplSDLRenderer2_DestroyFontsTexture();
    ImGui_ImplSDLRenderer2_CreateFontsTexture();
    g_baked_px = px;
}

/* The game's PIC1.PNG as the backdrop once the dump is known. */
SDL_Renderer* g_ren = nullptr;
SDL_Texture* g_pic = nullptr; int g_pic_w = 0, g_pic_h = 0; std::string g_pic_from;
void load_backdrop(const std::string& png_path)
{
    if (png_path == g_pic_from) return;
    g_pic_from = png_path;
    if (g_pic) { SDL_DestroyTexture(g_pic); g_pic = nullptr; }
    png_image im; memset(&im, 0, sizeof im); im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_file(&im, png_path.c_str())) return;
    im.format = PNG_FORMAT_RGBA;
    std::vector<unsigned char> px(PNG_IMAGE_SIZE(im));
    if (!png_image_finish_read(&im, nullptr, px.data(), 0, nullptr)) { png_image_free(&im); return; }
    g_pic = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, (int)im.width, (int)im.height);
    if (g_pic) { SDL_UpdateTexture(g_pic, nullptr, px.data(), (int)im.width * 4); SDL_SetTextureBlendMode(g_pic, SDL_BLENDMODE_BLEND);
                 g_pic_w = (int)im.width; g_pic_h = (int)im.height; }
}

/* ---- PS3 button legends, as in the game's menu ---------------------------- */
enum Glyph { G_CROSS, G_CIRCLE, G_DPAD };
struct Legend { Glyph g; const char* key; const char* what; };
bool pad_present()
{
    for (int i = 0; i < SDL_NumJoysticks(); i++) if (SDL_IsGameController(i)) return true;
    return false;
}
float glyph(ImDrawList* dl, ImVec2 p, float h, Glyph g)
{
    const float r = h * 0.5f, t = std::max(1.3f, h * 0.085f);
    const ImU32 body = IM_COL32(26, 30, 40, 235), rim = IM_COL32(150, 160, 176, 255);
    const ImVec2 c(p.x + r, p.y + r);
    if (g == G_DPAD) {
        const float a = h * 0.17f;
        dl->AddRectFilled(ImVec2(c.x - a, p.y + h * 0.06f), ImVec2(c.x + a, p.y + h * 0.94f), rim, a * 0.5f);
        dl->AddRectFilled(ImVec2(p.x + h * 0.06f, c.y - a), ImVec2(p.x + h * 0.94f, c.y + a), rim, a * 0.5f);
        dl->AddRectFilled(ImVec2(c.x - a + t, p.y + h * 0.06f + t), ImVec2(c.x + a - t, p.y + h * 0.94f - t), body, a * 0.4f);
        dl->AddRectFilled(ImVec2(p.x + h * 0.06f + t, c.y - a + t), ImVec2(p.x + h * 0.94f - t, c.y + a - t), body, a * 0.4f);
        return h;
    }
    dl->AddCircleFilled(c, r, body, 32);
    dl->AddCircle(c, r - t * 0.4f, rim, 32, t * 0.8f);
    const float k = h * 0.21f;
    if (g == G_CROSS) {
        const ImU32 cc = IM_COL32(124, 178, 232, 255);
        dl->AddLine(ImVec2(c.x - k, c.y - k), ImVec2(c.x + k, c.y + k), cc, t * 1.25f);
        dl->AddLine(ImVec2(c.x - k, c.y + k), ImVec2(c.x + k, c.y - k), cc, t * 1.25f);
    } else {
        dl->AddCircle(c, k * 1.12f, IM_COL32(255, 102, 102, 255), 24, t * 1.25f);
    }
    return h;
}
void legend_row(ImDrawList* dl, ImVec2 p, const Legend* it, int n)
{
    const float fs = ImGui::GetFontSize(), h = fs * 1.25f;
    const bool pad = pad_present();
    const ImU32 c = IM_COL32(200, 205, 214, 215);
    float x = p.x;
    for (int i = 0; i < n; i++) {
        if (pad) x += glyph(dl, ImVec2(x, p.y - (h - fs) * 0.5f), h, it[i].g) + fs * 0.4f;
        else { dl->AddText(ImVec2(x, p.y), IM_COL32(255, 255, 255, 235), it[i].key); x += ImGui::CalcTextSize(it[i].key).x + fs * 0.45f; }
        dl->AddText(ImVec2(x, p.y), c, it[i].what);
        x += ImGui::CalcTextSize(it[i].what).x + fs * 1.5f;
    }
}

/* A check's mark: done, missing, waiting, working. */
enum Mark { M_OK, M_BAD, M_WAIT, M_BUSY, M_WARN };
void mark(ImDrawList* dl, ImVec2 c, float r, Mark m)
{
    const float t = std::max(1.6f, r * 0.2f);
    switch (m) {
    case M_OK: {
        dl->AddCircleFilled(c, r, col(T.accent, 0.18f), 24);
        dl->AddPolyline(std::vector<ImVec2>{ ImVec2(c.x - r * 0.45f, c.y + r * 0.02f), ImVec2(c.x - r * 0.1f, c.y + r * 0.38f),
                                             ImVec2(c.x + r * 0.5f, c.y - r * 0.36f) }.data(), 3, col(T.accent), 0, t);
        break; }
    case M_BAD:
        dl->AddCircleFilled(c, r, IM_COL32(255, 90, 90, 46), 24);
        dl->AddLine(ImVec2(c.x - r * 0.38f, c.y - r * 0.38f), ImVec2(c.x + r * 0.38f, c.y + r * 0.38f), IM_COL32(255, 110, 110, 255), t);
        dl->AddLine(ImVec2(c.x - r * 0.38f, c.y + r * 0.38f), ImVec2(c.x + r * 0.38f, c.y - r * 0.38f), IM_COL32(255, 110, 110, 255), t);
        break;
    case M_WARN:
        dl->AddCircleFilled(c, r, IM_COL32(255, 200, 80, 40), 24);
        dl->AddLine(ImVec2(c.x, c.y - r * 0.5f), ImVec2(c.x, c.y + r * 0.12f), IM_COL32(255, 205, 90, 255), t);
        dl->AddCircleFilled(ImVec2(c.x, c.y + r * 0.45f), t * 0.6f, IM_COL32(255, 205, 90, 255));
        break;
    case M_WAIT:
        dl->AddCircle(c, r * 0.8f, col(T.dim, 0.7f), 24, t * 0.7f);
        break;
    case M_BUSY: {
        const float a0 = (float)ImGui::GetTime() * 5.0f;
        dl->PathArcTo(c, r * 0.8f, a0, a0 + 4.2f, 24);
        dl->PathStroke(col(T.accent), 0, t);
        break; }
    }
}
/* One line of a check list: the mark, the label, a dim detail after it. */
void check_row(Mark m, const char* label, const std::string& detail = "")
{
    const float fs = ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    mark(dl, ImVec2(p.x + fs * 0.6f, p.y + fs * 0.62f), fs * 0.6f, m);
    ImGui::SetCursorScreenPos(ImVec2(p.x + fs * 1.7f, p.y));
    ImGui::TextUnformatted(label);
    if (!detail.empty()) {
        ImGui::SameLine(0, fs * 0.6f);
        ImGui::PushStyleColor(ImGuiCol_Text, m == M_BAD ? ImVec4(1.0f, 0.62f, 0.62f, 1) : m == M_WARN ? ImVec4(1.0f, 0.83f, 0.5f, 1) : T.dim);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(detail.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
}
void dim(const char* t) { ImGui::PushStyleColor(ImGuiCol_Text, T.dim); ImGui::TextWrapped("%s", t); ImGui::PopStyleColor(); }
void heading(const char* t)
{
    ImGui::PushFont(g_head);
    ImGui::TextUnformatted(t);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, ImGui::GetFontSize() * 0.15f));
}
/* A copyable command or path, in a dark box. */
void code_box(const char* id, const std::string& text)
{
    const float fs = ImGui::GetFontSize();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0.40f));
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str(), nullptr, false, w - fs * 1.6f);
    ImGui::BeginChild(id, ImVec2(w, ts.y + fs * 1.3f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
    ImGui::SetCursorPos(ImVec2(fs * 0.8f, fs * 0.65f));
    ImGui::PushTextWrapPos(w - fs * 0.8f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

/* ---- the steps ------------------------------------------------------------ */
enum Page { P_WELCOME, P_FOLDER, P_TOOLS, P_GAME, P_FIRMWARE, P_BUILD, P_DONE };
const char* const k_steps[] = { "Welcome", "Install folder", "Build tools", "Your game", "PS3 firmware", "Build" };
Page g_page = P_WELCOME;
Page g_reached = P_WELCOME;
bool g_focus = true;               /* focus the page's main button on its first frame */
int g_nav_show = 0;
bool g_auto = false;               /* SETUP_AUTO: press on by itself */
int g_exit = -1;
void go(Page p)
{
    g_page = p; g_focus = true; g_nav_show = 8;
    if (p > g_reached) g_reached = p;
}
bool back_pressed()
{
    if (ImGui::IsAnyItemActive() || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) return false;
    return ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
}
/* The page's main button: wide, the accent colour, focused when the page opens. */
bool primary(const char* label, bool enabled = true)
{
    const float fs = ImGui::GetFontSize();
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(T.accent.x * 0.55f, T.accent.y * 0.55f, T.accent.z * 0.55f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(T.accent.x * 0.75f, T.accent.y * 0.75f, T.accent.z * 0.75f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, T.accent);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    if (g_focus && enabled) { ImGui::SetKeyboardFocusHere(); g_focus = false; }
    const bool r = ImGui::Button(label, ImVec2(std::max(fs * 10.0f, ImGui::CalcTextSize(label).x + fs * 2.4f), fs * 2.0f));
    ImGui::PopStyleColor(4);
    ImGui::EndDisabled();
    return r && enabled;
}
bool secondary(const char* label)
{
    const float fs = ImGui::GetFontSize();
    return ImGui::Button(label, ImVec2(std::max(fs * 7.0f, ImGui::CalcTextSize(label).x + fs * 2.0f), fs * 2.0f));
}

/* ---- 1. install folder ---------------------------------------------------- */
char g_dir[1024];
std::shared_ptr<Proc> g_pick_dir, g_pick_dump, g_pick_elf;
long long free_gb(std::string p)
{
    while (!p.empty() && !is_dir(p)) p = dirname_of(p);
    struct statvfs v; if (p.empty() || statvfs(p.c_str(), &v) != 0) return -1;
    return (long long)v.f_bavail * (long long)v.f_frsize / (1024LL * 1024 * 1024);
}
std::string folder_problem(const std::string& d)
{
    if (d.empty()) return "Choose a folder.";
    if (d[0] != '/') return "Give the whole path, starting with / or ~.";
    const std::string pkg = dirname_of(G.script);
    if (d == pkg || d.compare(0, pkg.size() + 1, pkg + "/") == 0)
        return "Choose a folder outside the download: an update replaces the download's folder.";
    return "";
}
void page_folder()
{
    heading("Where should it go?");
    dim("The build, your saves and your settings live in this folder. The game itself is not "
        "copied there, only linked, and an update of the download keeps everything in it.");
    ImGui::Dummy(ImVec2(0, 4));
    const float fs = ImGui::GetFontSize();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - fs * 8.5f);
    ImGui::InputText("##dir", g_dir, sizeof g_dir);
    ImGui::SameLine();
    const bool picking = g_pick_dir && g_pick_dir->state == 1;
    ImGui::BeginDisabled(picking || !has_desktop());
    if (ImGui::Button(picking ? "Choosing..." : "Browse...", ImVec2(fs * 7.8f, 0))) g_pick_dir = pick(true, "Install folder", untilde(g_dir));
    ImGui::EndDisabled();
    if (g_pick_dir && g_pick_dir->state == 2) {
        std::string got = untilde(g_pick_dir->out); g_pick_dir.reset();
        if (!got.empty()) snprintf(g_dir, sizeof g_dir, "%s", tilde(got).c_str());
    }
    const std::string d = untilde(g_dir);
    const std::string prob = folder_problem(d);
    ImGui::Dummy(ImVec2(0, 2));
    const long long gb = prob.empty() ? free_gb(d) : -1;
    if (!prob.empty()) check_row(M_BAD, prob.c_str());
    else {
        check_row(is_dir(d) ? M_OK : M_WAIT, is_dir(d) ? "The folder is there" : "The folder will be made");
        char b[96]; snprintf(b, sizeof b, "%lld GB free there (about %d GB needed)", gb, G.need_gb);
        check_row(gb >= G.need_gb ? M_OK : M_WARN, b, gb >= G.need_gb ? "" : "the build may run out of space");
    }
    ImGui::Dummy(ImVec2(0, fs * 0.6f));
    if (primary("NEXT", prob.empty()) || (g_auto && prob.empty())) go(P_TOOLS);
}

/* ---- 2. build tools ------------------------------------------------------- */
struct Tool { std::string name; bool ok; };
std::vector<Tool> g_tools; bool g_tools_checked = false; long long g_mem_gb = 0;
std::shared_ptr<Proc> g_apt;
/* The player's package manager: its install command, the packages under its names. */
struct PkgMgr { const char* distro; const char* show; const char* run; std::string pkgs; };
PkgMgr pkg_mgr()
{
    if (on_path("pacman"))  return { "Arch, CachyOS and Manjaro", "sudo pacman -S --needed ", "pkexec pacman -S --needed --noconfirm ", G.pac };
    if (on_path("dnf"))     return { "Fedora", "sudo dnf install ", "pkexec dnf install -y ", G.dnf };
    if (on_path("apt-get")) return { "Ubuntu, Debian and Pop!_OS", "sudo apt install ", "pkexec apt-get install -y ", G.apt };
    return { nullptr, "sudo apt install ", nullptr, G.apt };
}
void check_tools()
{
    g_tools.clear();
    for (const auto& c : words(G.cmds)) g_tools.push_back({ c, on_path(c) });
    for (const auto& m : words(G.pcs)) g_tools.push_back({ m + " (development files)", run_quiet("pkg-config --exists " + sh_quote(m)) == 0 });
    /* Headers by compiling an #include: Arch's vulkan-icd-loader has vulkan.pc
       without the headers (vulkan-headers), so pkg-config is not enough. */
    const char* cc = on_path("clang") ? "clang" : on_path("cc") ? "cc" : on_path("gcc") ? "gcc" : nullptr;
    if (cc) for (const auto& h : words(G.hdrs))
        g_tools.push_back({ h + " (headers)", run_quiet("printf '#include <%s>\\n' " + sh_quote(h) + " | " + cc + " -E -x c - >/dev/null 2>&1") == 0 });
    const bool venv = run_quiet("/usr/bin/python3 -c 'import ensurepip, venv'") == 0 || run_quiet("python3 -c 'import ensurepip, venv'") == 0;
    g_tools.push_back({ "python3 venv", venv });
    long kb = 0; if (FILE* f = fopen("/proc/meminfo", "r")) { char l[256]; while (fgets(l, sizeof l, f)) if (sscanf(l, "MemTotal: %ld", &kb) == 1) break; fclose(f); }
    g_mem_gb = (kb + 524288) / 1048576;
    g_tools_checked = true;
}
void page_tools()
{
    if (!g_tools_checked) check_tools();
    const bool installing = g_apt && g_apt->state == 1;
    if (g_apt && g_apt->state == 2 && g_tools_checked) { /* done: look again once */
        static Proc* seen = nullptr; if (seen != g_apt.get()) { seen = g_apt.get(); check_tools(); }
    }
    heading("Build tools");
    std::vector<std::string> miss;
    for (const auto& t : g_tools) if (!t.ok) miss.push_back(t.name);
    const float fs = ImGui::GetFontSize();
    if (miss.empty()) {
        dim("The compiler, CMake, Python and the libraries the port is built with are all installed.");
        ImGui::Dummy(ImVec2(0, 2));
        check_row(M_OK, "Everything is installed", std::to_string(g_tools.size()) + " checks");
    } else {
        const PkgMgr pm = pkg_mgr();
        dim(pm.distro ? (std::string("These are missing. On ") + pm.distro + " one command installs all of them:").c_str()
                      : "These are missing. On Ubuntu and Debian this command installs them (other systems name them alike):");
        ImGui::Dummy(ImVec2(0, 2));
        for (const auto& m : miss) check_row(M_BAD, m.c_str());
        ImGui::Dummy(ImVec2(0, 2));
        code_box("apt", pm.show + pm.pkgs);
    }
    if (g_mem_gb && g_mem_gb < 15) {
        char b[160]; snprintf(b, sizeof b, "%lld GB of memory", g_mem_gb);
        check_row(M_WARN, b, "16 GB or more is best: the build then uses fewer jobs and takes longer");
    }
    if (g_apt) {
        ImGui::Dummy(ImVec2(0, 2));
        std::lock_guard<std::mutex> lk(g_apt->m);
        std::string tail; int n = 0;
        for (auto it = g_apt->lines.rbegin(); it != g_apt->lines.rend() && n < 6; ++it, ++n) tail = *it + (tail.empty() ? "" : "\n") + tail;
        if (installing) check_row(M_BUSY, "Installing...", "");
        else check_row(g_apt->code == 0 ? M_OK : M_BAD, g_apt->code == 0 ? "The install finished" : "The install did not finish");
        if (!tail.empty()) code_box("aptlog", tail);
    }
    ImGui::Dummy(ImVec2(0, fs * 0.6f));
    if (miss.empty()) {
        if (primary("NEXT") || g_auto) go(P_GAME);
    } else {
        const PkgMgr pm = pkg_mgr();
        const bool can = pm.run && on_path("pkexec") && !installing;
        if (primary(installing ? "INSTALLING..." : "INSTALL THEM", can))
            g_apt = spawn(pm.run + pm.pkgs);
        ImGui::SameLine();
        if (secondary("CHECK AGAIN")) check_tools();
        if (!on_path("pkexec") || !pm.run)
            dim("Install them with your system's package manager, then press CHECK AGAIN.");
    }
}

/* ---- 3. your game --------------------------------------------------------- */
char g_dump_in[1024];
struct GameCheck {
    std::string asked, src;                 /* what was given, the PS3_GAME folder found in it */
    bool src_ok = false, title_ok = false, psarc_ok = false, psarc_split = false;
    std::string elf; bool elf_ok = false;   /* the decrypted executable, its hash right */
    std::vector<std::string> elf_tried;
    std::shared_ptr<Proc> hashing; std::vector<std::string> queue; std::string hashing_file;
    std::string elf_wrong;                  /* the last file tried that was not it */
} g_gc;
std::string g_elf_manual;
void game_check(const std::string& given)
{
    GameCheck c; c.asked = given;
    const std::string d = untilde(given);
    if (is_dir(d + "/PS3_GAME/USRDIR")) c.src = d + "/PS3_GAME";
    else if (is_dir(d + "/USRDIR")) c.src = d;
    else if (basename_of(d) == "USRDIR" && is_dir(d)) c.src = dirname_of(d);
    c.src_ok = !c.src.empty();
    if (c.src_ok) {
        if (FILE* f = fopen((c.src + "/PARAM.SFO").c_str(), "rb")) {
            std::string s; char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n); fclose(f);
            c.title_ok = s.find(G.title_id) != std::string::npos;
        }
        const std::string u = c.src + "/USRDIR/" + G.psarc;
        c.psarc_ok = file_size(u) > 0;
        if (!c.psarc_ok && file_size(u + ".66600") > 0) { c.psarc_ok = true; c.psarc_split = true; }
        load_backdrop(c.src + "/PIC1.PNG");
        /* Where RPCS3 or the player usually leaves the decrypted executable. */
        for (const std::string& e : { g_elf_manual, c.src + "/USRDIR/EBOOT.elf", c.src + "/USRDIR/EBOOT.ELF", c.src + "/EBOOT.elf",
                                      dirname_of(c.src) + "/EBOOT.elf", dirname_of(dirname_of(c.src)) + "/EBOOT.elf" })
            if (!e.empty() && is_file(e)) {
                bool dup = false; for (auto& q : c.queue) dup |= q == e;
                if (!dup) c.queue.push_back(e);
            }
    }
    g_gc = std::move(c);
}
void game_tick()
{
    GameCheck& c = g_gc;
    if (c.hashing && c.hashing->state == 2) {
        std::string h; { std::lock_guard<std::mutex> lk(c.hashing->m); h = c.hashing->out.substr(0, 64); }
        c.elf_tried.push_back(c.hashing_file);
        if (h.size() == 64 && G.sha.find(h) != std::string::npos) {   /* EBOOT_SHA: one or more, spaces between */ c.elf = c.hashing_file; c.elf_ok = true; c.queue.clear(); }
        else c.elf_wrong = c.hashing_file;
        c.hashing.reset();
    }
    if (!c.hashing && !c.elf_ok && !c.queue.empty()) {
        c.hashing_file = c.queue.front(); c.queue.erase(c.queue.begin());
        c.hashing = spawn("sha256sum " + sh_quote(c.hashing_file));
    }
}
bool game_ok() { return g_gc.src_ok && g_gc.title_ok && g_gc.psarc_ok && g_gc.elf_ok; }
void page_game()
{
    /* A folder already given (an update, GAME_DUMP): check it on arrival. */
    if (g_gc.asked.empty() && g_dump_in[0]) game_check(g_dump_in);
    game_tick();
    const float fs = ImGui::GetFontSize();
    heading("Your game");
    std::string need = "Your own dump of " + G.name + ", " + G.region + ": the folder that holds PS3_GAME.";
    dim(need.c_str());
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - fs * 8.5f);
    if (ImGui::InputText("##dump", g_dump_in, sizeof g_dump_in, ImGuiInputTextFlags_EnterReturnsTrue)) game_check(g_dump_in);
    if (ImGui::IsItemDeactivatedAfterEdit()) game_check(g_dump_in);
    ImGui::SameLine();
    const bool picking = g_pick_dump && g_pick_dump->state == 1;
    ImGui::BeginDisabled(picking || !has_desktop());
    const bool want_pick = !g_gc.src_ok && g_focus;
    if (want_pick) { ImGui::SetKeyboardFocusHere(); g_focus = false; }
    if (ImGui::Button(picking ? "Choosing..." : "Browse...", ImVec2(fs * 7.8f, 0)))
        g_pick_dump = pick(true, "The folder of your dump (holding PS3_GAME)", untilde(g_dump_in));
    ImGui::EndDisabled();
    if (g_pick_dump && g_pick_dump->state == 2) {
        std::string got = untilde(g_pick_dump->out); g_pick_dump.reset();
        if (!got.empty()) { snprintf(g_dump_in, sizeof g_dump_in, "%s", tilde(got).c_str()); game_check(g_dump_in); }
    }
    ImGui::Dummy(ImVec2(0, 2));
    const GameCheck& c = g_gc;
    if (c.asked.empty()) {
        check_row(M_WAIT, "PS3_GAME folder", "choose your dump's folder above");
    } else if (!c.src_ok) {
        check_row(M_BAD, "PS3_GAME folder", "no PS3_GAME/USRDIR in that folder");
    } else {
        check_row(M_OK, "PS3_GAME folder", tilde(c.src));
        check_row(c.title_ok ? M_OK : M_BAD, "The right game", c.title_ok ? G.region : "PARAM.SFO is not " + G.title_id + ": another game, region or version");
        std::string ps;
        if (c.psarc_ok) {
            long long sz = 0;
            if (c.psarc_split) for (int k = 66600; k < 66700; k++) { long long z = file_size(c.src + "/USRDIR/" + G.psarc + "." + std::to_string(k)); if (z < 0) break; sz += z; }
            else sz = file_size(c.src + "/USRDIR/" + G.psarc);
            char b[64]; snprintf(b, sizeof b, "%.1f GB", sz / 1073741824.0); ps = b;
            if (c.psarc_split) ps += ", in pieces (a FAT32 dump): joined into one file in the install folder";
        }
        check_row(c.psarc_ok ? M_OK : M_BAD, ("Game data, " + G.psarc).c_str(), !c.psarc_ok ? "missing from USRDIR" : ps);
        if (c.elf_ok) check_row(M_OK, "EBOOT.elf", tilde(c.elf) + "  (checked)");
        else if (c.hashing) check_row(M_BUSY, "EBOOT.elf", "checking " + tilde(c.hashing_file));
        else {
            check_row(M_BAD, "EBOOT.elf", c.elf_wrong.empty() ? "no decrypted executable found next to the dump"
                                                              : tilde(c.elf_wrong) + " is not the decrypted " + G.region + " executable");
            ImGui::Indent(fs * 1.7f);
            dim("EBOOT.BIN is encrypted. In RPCS3: Utilities > Decrypt PS3 Binaries, choose PS3_GAME/USRDIR/EBOOT.BIN. "
                "RPCS3 writes EBOOT.elf beside it; then choose it here or check again.");
            const bool p2 = g_pick_elf && g_pick_elf->state == 1;
            ImGui::BeginDisabled(p2 || !has_desktop());
            if (ImGui::Button(p2 ? "Choosing..." : "Choose EBOOT.elf...")) g_pick_elf = pick(false, "Your decrypted EBOOT.elf", c.src + "/USRDIR");
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Check again")) game_check(g_dump_in);
            ImGui::Unindent(fs * 1.7f);
        }
    }
    if (g_pick_elf && g_pick_elf->state == 2) {
        std::string got = untilde(g_pick_elf->out); g_pick_elf.reset();
        if (!got.empty()) { g_elf_manual = got; game_check(g_dump_in); }
    }
    ImGui::Dummy(ImVec2(0, fs * 0.6f));
    if (primary("NEXT", game_ok()) || (g_auto && game_ok())) go(P_FIRMWARE);
}

/* ---- 4. firmware ---------------------------------------------------------- */
std::string g_fw; bool g_fw_skip = false; double g_fw_next = 0;
void fw_check()
{
    g_fw.clear();
    const std::string cfg = env("XDG_CONFIG_HOME", (home() + "/.config").c_str());
    for (const std::string& c : { env("PS3_DEV_FLASH"), untilde(g_dir) + "/dev_flash", home() + "/.var/app/net.rpcs3.RPCS3/config/rpcs3/dev_flash",
                                  cfg + "/rpcs3/dev_flash" })
        if (!c.empty() && is_dir(c + "/sys/external")) { g_fw = c; return; }
}
void page_firmware()
{
    if (ImGui::GetTime() >= g_fw_next) { fw_check(); g_fw_next = ImGui::GetTime() + 2.0; }   /* looks again by itself */
    const float fs = ImGui::GetFontSize();
    heading("PS3 firmware");
    dim("The game reads fonts and system files from the PS3's own system software, installed in RPCS3.");
    ImGui::Dummy(ImVec2(0, 2));
    if (!g_fw.empty()) check_row(M_OK, "Firmware found", tilde(g_fw));
    else {
        check_row(M_BAD, "Firmware not installed");
        ImGui::Indent(fs * 1.7f);
        dim("Install RPCS3 (rpcs3.net, or Flathub), open it, choose File > Install Firmware and pick PS3UPDAT.PUP, "
            "the PS3 system software from playstation.com. This page sees it as soon as it is there.");
        ImGui::Unindent(fs * 1.7f);
    }
    ImGui::Dummy(ImVec2(0, fs * 0.6f));
    if (g_fw.empty()) {
        if (primary("CHECK AGAIN")) fw_check();
        ImGui::SameLine();
        if (secondary("Go on without it")) { g_fw_skip = true; go(P_BUILD); }
    } else if (primary("BUILD THE GAME") || g_auto) { g_fw_skip = false; go(P_BUILD); }
}

/* ---- 5. build ------------------------------------------------------------- */
std::shared_ptr<Proc> g_build;
struct Stage { const char* name; const char* key; float weight; };
const Stage k_stages[] = {
    { "Copying the port's files and linking your game", "== 1/5", 0.03f },
    { "Toolkit: ps3recomp, Dear ImGui, Python tools",   "-- toolkit", 0.07f },
    { "Translating your executable",                     "-- translating", 0.14f },
    { "Compiling",                                       "-- compiling", 0.76f },
};
int g_stage = -1; int g_ninja_n = 0, g_ninja_total = 0; double g_t0 = 0, g_stage_t0 = 0;
std::string g_log; bool g_cancel_ask = false;
std::vector<std::string> g_ninja_skip;
void build_start()
{
    std::vector<std::string> e = {
        "INSTALL_DIR=" + untilde(g_dir), "GAME_DUMP=" + g_gc.src, "EBOOT_ELF=" + g_gc.elf,
        "ASSUME_YES=1", "NO_PLAY=1", "NO_GUI=1", std::string("FIRMWARE_SKIP=") + (g_fw_skip ? "1" : ""),
    };
    g_build = spawn(sh_quote(G.script) + " --setup", e);
    g_stage = 0; g_ninja_n = g_ninja_total = 0; g_t0 = g_stage_t0 = ImGui::GetTime(); g_log.clear(); g_cancel_ask = false;
}
void build_tick()
{
    if (!g_build) return;
    std::vector<std::string> fresh;
    { std::lock_guard<std::mutex> lk(g_build->m); fresh.swap(g_build->fresh); }
    for (const auto& l : fresh) {
        for (int i = 0; i < (int)(sizeof k_stages / sizeof k_stages[0]); i++)
            if (l.compare(0, strlen(k_stages[i].key), k_stages[i].key) == 0 && i > g_stage) { g_stage = i; g_stage_t0 = ImGui::GetTime(); }
        size_t lg = l.find("(log: ");
        if (lg != std::string::npos) { g_log = l.substr(lg + 6); if (!g_log.empty() && g_log.back() == ')') g_log.pop_back(); }
        int a = 0, b = 0;
        if (g_stage == 3 && l.size() > 3 && l[0] == '[' && sscanf(l.c_str(), "[%d/%d]", &a, &b) == 2 && b > 0) { g_ninja_n = a; g_ninja_total = b; }
    }
    if (g_build->state == 2) {
        const bool ok = g_build->code == 0;
        if (ok) { go(P_DONE); }
    }
}
std::string hms(double s)
{
    char b[32]; int t = (int)s;
    if (t >= 3600) snprintf(b, sizeof b, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60); else snprintf(b, sizeof b, "%d:%02d", t / 60, t % 60);
    return b;
}
void bar(float f, float h, bool pulse)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col(T.frame), h * 0.5f);
    if (pulse) {
        const float t = (float)fmod(ImGui::GetTime() * 0.45, 1.0), x0 = p.x + (w + w * 0.25f) * t - w * 0.25f;
        dl->PushClipRect(p, ImVec2(p.x + w, p.y + h), true);
        dl->AddRectFilled(ImVec2(x0, p.y), ImVec2(x0 + w * 0.25f, p.y + h), col(T.accent, 0.85f), h * 0.5f);
        dl->PopClipRect();
    } else if (f > 0) dl->AddRectFilled(p, ImVec2(p.x + w * std::min(1.0f, f), p.y + h), col(T.accent), h * 0.5f);
    ImGui::Dummy(ImVec2(w, h));
}
void page_build()
{
    if (!g_build) build_start();
    build_tick();
    const float fs = ImGui::GetFontSize();
    const bool running = g_build && g_build->state == 1;
    const bool failed = g_build && g_build->state == 2 && g_build->code != 0;
    heading(failed ? "The build stopped" : "Building the game");
    if (!failed) dim("This takes half an hour or more the first time. Your computer stays usable meanwhile; "
                     "closing this window stops the build, and the next start carries on where it stopped.");
    ImGui::Dummy(ImVec2(0, 2));
    /* overall */
    float done = 0;
    for (int i = 0; i < 4; i++) {
        float f = i < g_stage ? 1.0f : i > g_stage ? 0.0f
                : i == 3 && g_ninja_total ? (float)g_ninja_n / g_ninja_total : 0.0f;
        done += k_stages[i].weight * f;
    }
    if (!failed) {
        char b[96]; snprintf(b, sizeof b, "%d%%   %s", (int)(done * 100), hms(ImGui::GetTime() - g_t0).c_str());
        bar(done, fs * 0.55f, false);
        ImGui::PushStyleColor(ImGuiCol_Text, T.dim); ImGui::TextUnformatted(b); ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 2));
    }
    for (int i = 0; i < 4; i++) {
        Mark m = i < g_stage ? M_OK : i > g_stage ? M_WAIT : failed ? M_BAD : M_BUSY;
        std::string detail;
        if (i == g_stage && running) {
            detail = hms(ImGui::GetTime() - g_stage_t0);
            if (i == 3 && g_ninja_total) detail = std::to_string(g_ninja_n) + " of " + std::to_string(g_ninja_total) + "   " + detail;
        }
        check_row(m, k_stages[i].name, detail);
    }
    ImGui::Dummy(ImVec2(0, 2));
    /* the last lines of the log */
    if (g_build) {
        std::string tail; int n = 0;
        { std::lock_guard<std::mutex> lk(g_build->m);
          for (auto it = g_build->lines.rbegin(); it != g_build->lines.rend() && n < (failed ? 10 : 5); ++it) {
              if (it->empty()) continue;
              std::string l = *it; if (l.size() > 160) l = l.substr(0, 157) + "...";
              tail = l + (tail.empty() ? "" : "\n") + tail; n++;
          } }
        ImGui::PushStyleColor(ImGuiCol_Text, T.dim);
        code_box("log", tail.empty() ? std::string("...") : tail);
        ImGui::PopStyleColor();
    }
    if (!g_log.empty()) { std::string l = "Log: " + tilde(g_log); dim(l.c_str()); }
    ImGui::Dummy(ImVec2(0, fs * 0.4f));
    if (failed) {
        if (primary("TRY AGAIN")) { g_build.reset(); }
        ImGui::SameLine();
        if (!g_log.empty() && secondary("OPEN THE LOG")) spawn("xdg-open " + sh_quote(g_log));
        ImGui::SameLine();
        if (secondary("BACK")) { g_build.reset(); go(P_GAME); }
    } else if (running) {
        if (!g_cancel_ask) { if (secondary("STOP")) g_cancel_ask = true; }
        else {
            ImGui::TextUnformatted("Stop the build? The next start carries on from here.");
            if (primary("KEEP BUILDING")) g_cancel_ask = false;
            ImGui::SameLine();
            if (secondary("STOP")) { stop(g_build); g_exit = 0; }
        }
    }
}

/* ---- welcome and done ------------------------------------------------------ */
bool g_update = false;          /* built before, from an older download */
bool g_resume = false;          /* a set-up that was started and did not finish */
void page_welcome()
{
    const float fs = ImGui::GetFontSize();
    if (g_resume) {
        heading("Carry on with the set-up");
        std::string t = "The set-up of " + G.name + " in " + tilde(G.prev_dir) + " did not finish. It carries on where it "
                        "stopped: your folder and game are filled in, and what was already built is kept.";
        ImGui::TextWrapped("%s", t.c_str());
    } else if (g_update) {
        heading("A new version");
        std::string t = "Version " + G.version + " of the port is here. It is built again in " + tilde(G.prev_dir) +
                        " from your game, as the first time; your saves and settings stay.";
        ImGui::TextWrapped("%s", t.c_str());
    } else {
        heading("Build it from your own game");
        ImGui::TextWrapped("No game code comes with this download. The port is built on this computer from your copy of %s, "
                           "once; after that the game starts straight away.", G.name.c_str());
        ImGui::Dummy(ImVec2(0, 4));
        dim("You need:");
        check_row(M_WAIT, "Your dump of the game", G.region);
        check_row(M_WAIT, "Its EBOOT.BIN decrypted to EBOOT.elf", "RPCS3 does this: Utilities > Decrypt PS3 Binaries");
        check_row(M_WAIT, "The PS3 firmware installed in RPCS3", "File > Install Firmware");
        char b[96]; snprintf(b, sizeof b, "About %d GB of free space and 16 GB of memory", G.need_gb);
        check_row(M_WAIT, b, "the build takes half an hour or more");
    }
    ImGui::Dummy(ImVec2(0, fs * 0.8f));
    if (primary(g_resume ? "CARRY ON" : g_update ? "UPDATE" : "START") || g_auto) go(P_FOLDER);
    ImGui::SameLine();
    if (secondary("QUIT")) g_exit = 0;
}
void page_done()
{
    const float fs = ImGui::GetFontSize();
    heading("Ready");
    std::string t = G.name + " is built in " + tilde(untilde(g_dir)) + ". From now on it starts straight away.";
    ImGui::TextWrapped("%s", t.c_str());
    dim("Connect your controller before you press Play. In the game, the controller's home button (or F1) opens the menu.");
    ImGui::Dummy(ImVec2(0, fs * 0.8f));
    if (primary("PLAY")) g_exit = 10;
    ImGui::SameLine();
    if (secondary("QUIT")) g_exit = 0;
    if (g_auto) g_exit = 0;
}

/* ---- the screen ------------------------------------------------------------ */
void draw_backdrop(const ImVec2& d)
{
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilledMultiColor(ImVec2(0, 0), d, col(T.bg_top), col(T.bg_top, 1), col(T.bg_bottom), col(T.bg_bottom));
    if (g_pic) {
        const float da = d.x / d.y, ia = (float)g_pic_w / (float)g_pic_h;
        ImVec2 uv0(0, 0), uv1(1, 1);
        if (da > ia) { const float v = ia / da; uv0.y = (1 - v) * 0.5f; uv1.y = 1 - uv0.y; }
        else         { const float u = da / ia; uv0.x = (1 - u) * 0.5f; uv1.x = 1 - uv0.x; }
        bg->AddImage((ImTextureID)(intptr_t)g_pic, ImVec2(0, 0), d, uv0, uv1, IM_COL32(255, 255, 255, 150));
    }
    /* darker on the left where the text is, all the way across (no edge) */
    const ImU32 dark = IM_COL32(0, 0, 0, 225), mid = IM_COL32(0, 0, 0, g_pic ? 70 : 20);
    bg->AddRectFilledMultiColor(ImVec2(0, 0), d, dark, mid, mid, dark);
    if (!g_pic) {   /* a soft glow of the accent, top right, until the game's picture is known */
        for (int i = 6; i >= 1; i--)
            bg->AddCircleFilled(ImVec2(d.x * 0.92f, d.y * 0.05f), d.y * 0.16f * i, col(T.accent, 0.012f), 64);
    }
}
void frame()
{
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 d = io.DisplaySize;
    const float fs = ImGui::GetFontSize();
    if (g_nav_show > 0) { g_nav_show--; ImGuiContext& g = *ImGui::GetCurrentContext(); if (g.NavId) { g.NavCursorVisible = true; g.NavHighlightItemUnderNav = true; } }
    draw_backdrop(d);
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    /* the title, top left, as the game's start screen */
    const ImVec2 tp(d.x * 0.06f, d.y * 0.08f);
    const float th = fs * 3.4f;
    bg->AddText(g_title, th, tp, IM_COL32(255, 255, 255, 255), G.name.c_str());
    const float uy = tp.y + th * 1.06f;
    bg->AddRectFilled(ImVec2(tp.x + 4, uy), ImVec2(tp.x + 4 + fs * 5.0f, uy + 5), col(T.accent));
    std::string sub = "SET-UP   " + G.version;
    bg->AddText(g_body, fs, ImVec2(tp.x + 4 + fs * 5.8f, uy - fs * 0.35f), col(T.dim), sub.c_str());

    /* the steps, down the left */
    const float top = uy + fs * 2.6f;
    const float left_w = fs * 13.0f;
    for (int i = 0; i < 6; i++) {
        const Page p = (Page)i;
        const bool cur = g_page == p || (g_page == P_DONE && i == 5);
        const bool done = (int)g_reached > i && !cur;
        const ImVec2 r(tp.x, top + i * fs * 2.3f);
        if (cur) bg->AddRectFilled(ImVec2(r.x, r.y - fs * 0.15f), ImVec2(r.x + fs * 0.22f, r.y + fs * 1.45f), col(T.accent));
        if (done || (g_page == P_DONE && i == 5)) mark(bg, ImVec2(r.x + fs * 1.35f, r.y + fs * 0.65f), fs * 0.5f, M_OK);
        bg->AddText(g_body, fs * 1.08f, ImVec2(r.x + fs * 2.3f, r.y), cur ? IM_COL32(255, 255, 255, 255) : done ? col(T.text, 0.8f) : col(T.dim, 0.7f), k_steps[i]);
    }

    /* the page, beside them */
    const float x0 = tp.x + left_w;
    float w = d.x - x0 - d.x * 0.06f; if (w > fs * 46.0f) w = fs * 46.0f;
    const float h = d.y - top - fs * 3.6f;
    ImGui::SetNextWindowPos(ImVec2(x0, top - fs * 0.8f), ImGuiCond_Always);
    /* as tall as the page, no taller than the window */
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, h));
    ImGui::Begin("##page", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
    switch (g_page) {
    case P_WELCOME:  page_welcome(); break;
    case P_FOLDER:   page_folder(); break;
    case P_TOOLS:    page_tools(); break;
    case P_GAME:     page_game(); break;
    case P_FIRMWARE: page_firmware(); break;
    case P_BUILD:    page_build(); break;
    case P_DONE:     page_done(); break;
    }
    ImGui::NavMoveRequestTryWrapping(ImGui::GetCurrentWindow(), ImGuiNavMoveFlags_LoopY);
    ImGui::End();
    /* Circle, Escape: the page before (not while building). */
    if (g_page > P_WELCOME && g_page < P_BUILD && back_pressed()) go((Page)(g_page - 1));
    { static const Legend lg[] = { { G_DPAD, "Arrows / Tab", "Move" }, { G_CROSS, "Enter", "Select" }, { G_CIRCLE, "Esc", "Back" } };
      legend_row(bg, ImVec2(tp.x, d.y - fs * 2.2f), lg, g_page > P_WELCOME && g_page < P_BUILD ? 3 : 2); }
}

} /* namespace */

int main(int, char**)
{
    G.name = env("GAME_NAME", "MotorStorm"); G.slug = env("SLUG"); G.title_id = env("TITLE_ID"); G.region = env("REGION");
    G.sha = env("EBOOT_SHA"); G.psarc = env("PSARC"); G.version = env("VERSION", "dev"); G.script = env("SETUP_SCRIPT");
    G.fonts = env("SETUP_FONTS"); G.theme = env("SETUP_THEME", "apocalypse"); G.apt = env("APT_PKGS"); G.pac = env("PAC_PKGS"); G.dnf = env("DNF_PKGS"); G.cmds = env("NEED_CMDS"); G.hdrs = env("NEED_HDR");
    G.pcs = env("NEED_PC"); G.prev_dir = env("SETUP_PREV_DIR"); G.need_gb = atoi(env("NEED_GB", "25").c_str());
    const bool had = !G.prev_dir.empty() && is_dir(G.prev_dir + "/disc/PS3_GAME");
    g_update = had && is_file(G.prev_dir + "/.installed-version");
    g_resume = had && !g_update;
    g_auto = !env("SETUP_AUTO").empty();
    theme_pick();
    if (had) snprintf(g_dir, sizeof g_dir, "%s", tilde(G.prev_dir).c_str());
    else snprintf(g_dir, sizeof g_dir, "%s", is_dir(home() + "/Games") ? ("~/Games/" + G.slug).c_str() : ("~/.local/share/" + G.slug).c_str());
    if (!env("INSTALL_DIR").empty()) snprintf(g_dir, sizeof g_dir, "%s", tilde(env("INSTALL_DIR")).c_str());   /* as the script */
    snprintf(g_dump_in, sizeof g_dump_in, "%s", env("GAME_DUMP").c_str());
    if (had) { snprintf(g_dump_in, sizeof g_dump_in, "%s", tilde(G.prev_dir + "/disc").c_str()); }

    if (!env("WAYLAND_DISPLAY").empty()) SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland,x11");
    SDL_SetHint(SDL_HINT_APP_NAME, (G.name + " set-up").c_str());
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER) != 0) {
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11");
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER) != 0) { fprintf(stderr, "setup: %s\n", SDL_GetError()); return 3; }
    }
    SDL_DisplayMode dm; int ww = 1280, wh = 800;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0) { ww = std::min(1440, dm.w * 3 / 4); wh = std::min(900, dm.h * 3 / 4); if (ww < 960) ww = 960; if (wh < 640) wh = 640; }
    SDL_Window* win = SDL_CreateWindow((G.name + " set-up").c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) { fprintf(stderr, "setup: %s\n", SDL_GetError()); return 3; }
    g_ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!g_ren) g_ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_ren) { fprintf(stderr, "setup: %s\n", SDL_GetError()); return 3; }
    SDL_SetWindowMinimumSize(win, 900, 600);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL2_InitForSDLRenderer(win, g_ren);
    ImGui_ImplSDLRenderer2_Init(g_ren);
    ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_AutoAll);
    style();

    const char* start_page = getenv("SETUP_PAGE");
    if (start_page && *start_page) { g_page = g_reached = (Page)atoi(start_page); }
    if (g_page >= P_GAME && *g_dump_in) game_check(g_dump_in);
    const std::string shot = env("SETUP_SHOT");
    int frames = 0;

    while (g_exit < 0) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            ImGui_ImplSDL2_ProcessEvent(&ev);
            if (ev.type == SDL_QUIT) {
                if (g_build && g_build->state == 1) stop(g_build);
                g_exit = 0;
            }
        }
        /* The fonts at the window's pixel size (crisp on a scaled desktop). */
        int lw, lh, pw, ph; SDL_GetWindowSize(win, &lw, &lh); SDL_GetRendererOutputSize(g_ren, &pw, &ph);
        const float scale = lh > 0 ? (float)ph / (float)lh : 1.0f;
        const float px = font_px_for((float)lh);
        static float baked_scale = 0;
        if (px != g_baked_px || scale != baked_scale) { bake_fonts(px, scale); baked_scale = scale; }
        SDL_RenderSetScale(g_ren, scale, scale);

        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        ImGui::PushFont(g_body);
        frame();
        ImGui::PopFont();
        ImGui::Render();
        SDL_SetRenderDrawColor(g_ren, 0, 0, 0, 255);
        SDL_RenderClear(g_ren);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), g_ren);
        if (!shot.empty() && ++frames == 20) {
            SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, pw, ph, 32, SDL_PIXELFORMAT_ARGB8888);
            if (s) { SDL_RenderReadPixels(g_ren, nullptr, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch); SDL_SaveBMP(s, shot.c_str()); SDL_FreeSurface(s); }
            g_exit = 0;
        }
        SDL_RenderPresent(g_ren);
        if (!(SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) && !(g_build && g_build->state == 1)) SDL_Delay(30);
    }
    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(g_ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return g_exit;
}
