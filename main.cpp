#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/imgcodecs.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// A local, manually enabled prototype. It does not inspect game memory.
constexpr double kThreshold = 0.76;
constexpr int kSearchWidth = 480;
constexpr double kMouseGain = 0.48; // tune for your in-game sensitivity

bool gameFocused() {
    HWND w = GetForegroundWindow();
    if (!w) return false;
    wchar_t title[512]{};
    GetWindowTextW(w, title, 512);
    std::wstring s(title);
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    if (s.find(L"counter-strike") == std::wstring::npos) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t path[32768]{}; DWORD len = 32768;
    BOOL ok = QueryFullProcessImageNameW(p, 0, path, &len);
    CloseHandle(p);
    if (!ok) return false;
    std::wstring name = fs::path(path).filename().wstring();
    for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
    return name == L"hl.exe" || name == L"cstrike.exe" || name == L"cs.exe";
}

bool key(WORD vk, bool down) {
    INPUT i{}; i.type = INPUT_KEYBOARD;
    i.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    i.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
    if (vk == VK_LEFT || vk == VK_RIGHT) i.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    return SendInput(1, &i, sizeof(i)) == 1;
}
void tap(WORD vk) {
    if (!gameFocused()) return;
    key(vk, true); Sleep(35); key(vk, false);
}
void moveMouse(int x, int y) {
    if (!gameFocused() || (!x && !y)) return;
    INPUT i{}; i.type = INPUT_MOUSE; i.mi.dx = x; i.mi.dy = y;
    i.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &i, sizeof(i));
}
void shoot() {
    if (!gameFocused()) return;
    INPUT a{}; a.type = INPUT_MOUSE; a.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    INPUT b{}; b.type = INPUT_MOUSE; b.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(1, &a, sizeof(a)); Sleep(35); SendInput(1, &b, sizeof(b));
}
struct Movement {
    bool w = false;
    void forward(bool on) {
        if (on == w || (on && !gameFocused())) return;
        if (key('W', on)) w = on;
    }
    ~Movement() { forward(false); }
};

cv::Mat capture() {
    if (!gameFocused()) return {};
    HWND win = GetForegroundWindow(); RECT r{}; POINT p{0,0};
    if (!GetClientRect(win, &r) || !ClientToScreen(win, &p)) return {};
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w < 200 || h < 150 || w > 7680 || h > 4320) return {};
    HDC screen = GetDC(nullptr);
    if (!screen) return {};
    HDC dc = CreateCompatibleDC(screen);
    if (!dc) { ReleaseDC(nullptr, screen); return {}; }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
    cv::Mat out;
    if (bmp && pixels) {
        HGDIOBJ old = SelectObject(dc, bmp);
        if (old && old != HGDI_ERROR) {
            if (BitBlt(dc, 0, 0, w, h, screen, p.x, p.y, SRCCOPY | CAPTUREBLT)) {
                GdiFlush();
                cv::Mat bgra(h, w, CV_8UC4, pixels);
                cv::cvtColor(bgra, out, cv::COLOR_BGRA2BGR);
            }
            SelectObject(dc, old);
        }
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(dc); ReleaseDC(nullptr, screen);
    if (!gameFocused()) return {};
    return out;
}

std::vector<cv::Mat> loadTargets() {
    std::vector<cv::Mat> result;
    for (const auto& e : fs::directory_iterator("targets")) {
        if (!e.is_regular_file()) continue;
        auto ext = e.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
        if (ext != ".png" && ext != ".jpg" && ext != ".bmp" && ext != ".jpeg") continue;
        auto t = cv::imread(e.path().string(), cv::IMREAD_COLOR);
        if (t.empty() || t.cols < 12 || t.rows < 18 || t.cols > 400 || t.rows > 500) continue;
        cv::Scalar mean, sd; cv::meanStdDev(t, mean, sd);
        if (sd[0]+sd[1]+sd[2] < 12) continue;
        result.push_back(t);
        if (result.size() >= 12) break;
    }
    std::cout << "Templates loaded: " << result.size() << "\n";
    return result;
}
struct Target { cv::Point2d aim{}; double score = -1; };
Target findTarget(const cv::Mat& frame, const std::vector<cv::Mat>& templates) {
    double s = std::min(1.0, static_cast<double>(kSearchWidth)/frame.cols);
    cv::Mat small; cv::resize(frame, small, {}, s, s, cv::INTER_AREA);
    // Ignore the HUD, weapon and peripheral edges; scan the visible play area.
    int x0 = static_cast<int>(small.cols*.04), y0 = static_cast<int>(small.rows*.08);
    cv::Rect roi(x0,y0,small.cols-2*x0,static_cast<int>(small.rows*.72));
    cv::Mat scene = small(roi);
    Target best;
    for (const auto& t : templates) {
        for (double m : {0.60, 0.82, 1.0, 1.30, 1.65}) {
            int tw = cvRound(t.cols*s*m), th = cvRound(t.rows*s*m);
            if (tw < 9 || th < 13 || tw >= scene.cols || th >= scene.rows) continue;
            cv::Mat scaled, scores;
            cv::resize(t, scaled, {tw,th}, 0,0, s*m < 1 ? cv::INTER_AREA : cv::INTER_LINEAR);
            cv::matchTemplate(scene, scaled, scores, cv::TM_CCOEFF_NORMED);
            double val; cv::Point pos;
            cv::minMaxLoc(scores,nullptr,&val,nullptr,&pos);
            if (std::isfinite(val) && val > best.score) {
                best.score = val;
                best.aim = {(pos.x+x0+tw*.5)/s, (pos.y+y0+th*.45)/s};
            }
        }
    }
    return best;
}

int main() {
    SetProcessDPIAware();
    // Resolve data directories relative to the executable, not the launcher's cwd.
    wchar_t exe[32768]{};
    DWORD n = GetModuleFileNameW(nullptr, exe, 32768);
    if (n && n < 32768) fs::current_path(fs::path(exe).parent_path());
    fs::create_directories("targets"); fs::create_directories("captures");
    std::cout << "CS 1.6 offline bot prototype v2\nLOCAL GAME WITH BOTS ONLY.\n"
                 "Type LOCAL to confirm you are in an offline match: ";
    std::string consent; std::getline(std::cin, consent);
    if (consent != "LOCAL") return 0;
    std::cout << "6 screenshot (paused), 7 reload targets, 8 start/stop, 9 exit.\n";
    auto templates = loadTargets();
    bool active = false; Movement move;
    auto lastShot = Clock::now(), nextTurn = Clock::now();
    auto lastWarn = Clock::now() - 5s;
    std::mt19937 rng(std::random_device{}());
    int dir = 1, shots = 0, stable = 0, captureNo = 0;
    int roamPhase = 0;
    auto lastLog = Clock::now() - 2s;
    cv::Point2d previous{};
    std::array<bool,4> was{};
    auto edge = [&](int idx, int vk){ bool now = (GetAsyncKeyState(vk)&0x8000)!=0; bool e = now&&!was[idx]; was[idx]=now; return e; };
    try {
        while (true) {
            bool snap = edge(0,'6'), reload = edge(1,'7'), toggle = edge(2,'8'), quit = edge(3,'9');
            if (quit) break;
            if (reload) { active=false; move.forward(false); templates=loadTargets(); }
            if (toggle) {
                active = !active && gameFocused() && !templates.empty();
                stable = 0; roamPhase = 0; nextTurn=Clock::now();
                if (!active) move.forward(false);
                std::cout << (active ? "RUNNING\n" : "PAUSED (game must be focused and templates loaded)\n");
            }
            if (!gameFocused()) { active=false; move.forward(false); stable=0; Sleep(30); continue; }
            if (snap && !active) {
                auto f = capture();
                if (!f.empty()) {
                    fs::path p;
                    do { p=fs::path("captures")/("shot_"+std::to_string(++captureNo)+".png"); } while (fs::exists(p));
                    cv::imwrite(p.string(),f); std::cout << "Saved " << p.string() << "\n";
                }
            }
            if (!active) { Sleep(25); continue; }
            auto f=capture();
            if (f.empty() || cv::mean(f)[0]+cv::mean(f)[1]+cv::mean(f)[2] < 8) {
                active=false; move.forward(false);
                if (Clock::now()-lastWarn>2s) { std::cout << "Capture failed/black. Use windowed mode.\n"; lastWarn=Clock::now(); }
                continue;
            }
            auto t=findTarget(f,templates);
            if (!gameFocused() || (GetAsyncKeyState('9')&0x8000)) { active=false; move.forward(false); stable=0; continue; }
            if (GetAsyncKeyState('8')&0x8000) { Sleep(20); continue; }
            auto now=Clock::now();
            if (now-lastLog >= 1s) {
                std::cout << (t.score >= kThreshold ? "TARGET" : "SEARCH")
                          << " score=" << t.score << " threshold=" << kThreshold << std::endl;
                lastLog=now;
            }
            if (t.score >= kThreshold) {
                move.forward(false);
                roamPhase=0; nextTurn=now;
                stable=(stable>0 && cv::norm(t.aim-previous)<f.cols*.12)?stable+1:1;
                previous=t.aim;
                double dx=t.aim.x-f.cols*.5, dy=t.aim.y-f.rows*.5;
                auto step=[](double v){ return std::clamp(static_cast<int>(std::lround(v*kMouseGain)),-80,80); };
                moveMouse(step(dx),step(dy));
                double tol=std::max(5.0,f.cols*.009);
                if (stable>=2 && std::abs(dx)<tol && std::abs(dy)<tol && now-lastShot>180ms) {
                    shoot(); lastShot=now;
                    if (++shots>=20) { tap('R'); shots=0; Sleep(900); }
                }
            } else {
                stable=0;
                // Local roaming: stop and sweep the camera using bound arrow keys.
                // Short pulses release the key before the next screen capture.
                // No map data or reliable obstacle detection is available.
                if (roamPhase == 0) {
                    move.forward(false);
                    if (now >= nextTurn) {
                        dir = (rng()%2) ? 1 : -1;
                        roamPhase = 1;
                        nextTurn = now + 1100ms;
                    }
                } else if (roamPhase == 1) {
                    move.forward(false);
                    if (now >= nextTurn) {
                        roamPhase = 2;
                        nextTurn = now + 700ms;
                    } else if (gameFocused()) {
                        WORD turnKey = dir > 0 ? VK_RIGHT : VK_LEFT;
                        if (key(turnKey, true)) {
                            Sleep(130);
                            key(turnKey, false);
                        }
                    }
                } else {
                    if (now >= nextTurn) {
                        move.forward(false);
                        roamPhase=0;
                        nextTurn=now+160ms;
                    } else {
                        move.forward(true);
                    }
                }
            }
            Sleep(22);
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
