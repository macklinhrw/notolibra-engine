// Copyright 2026 The Notolibra Authors
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Hidden smoke check of NotolibraEngine.framework from a plain AppKit host
// (no gpui): init inside -[NSApplication run], attach mode, a tab, frames as
// IOSurfaces, navigation callbacks, script, JavaScript dialogs, a
// permission prompt as data, closing a tab while it plays sound, a
// drop-shadow animating between colour spaces, the app's scripts on a page
// requiring Trusted Types, an SVG shape animating opacity with scale, and a
// script whose renderer dies before it runs (answered NE_ERR_GONE). No windows; activation
// policy "prohibited"; audio goes to a fake output (--disable-audio-output),
// so nothing is heard.
//
//   test/engine/run_smoke [out_dir]
// Prints PASS/FAIL lines and a summary; exits non-zero on failure.

#import <AppKit/AppKit.h>
#include <IOSurface/IOSurface.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "ne_engine.h"

static ne_app* g_app;
static ne_window* g_window;
static ne_tab* g_tab;
static ne_tab* g_audio_tab;
static int g_frames;
static uint64_t g_last_frame;
static size_t g_frame_w, g_frame_h;
static int g_surface_kind = 0;
static uint32_t g_ca_context_id = 0;
static int g_snap_calls = 0;
static int g_snap_w = 0, g_snap_h = 0;
static ne_status g_snap_status = NE_ERR_GONE;
static bool g_snap_has_pixels = false;
static double g_first_frame_s = -1, g_start_s;
static int g_failures;
static std::vector<std::string> g_requests;
static std::string g_title;
static bool g_allow_permission = false;
static bool g_remember_permission = false;
static uint16_t g_http_port = 0;
static std::atomic<int> g_blocked_hits = 0;
static std::atomic<int> g_blocked_checks = 0;
static bool g_invalid_rejected = false;
static bool g_component_installed = false;
static bool g_duplicate_rejected = false;
static std::vector<uint8_t> g_component;

static uint16_t StartLocalServer() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(fd, 8) != 0) {
    close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    close(fd);
    return 0;
  }
  uint16_t port = ntohs(addr.sin_port);
  std::thread([fd] {
    const char resp[] =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
        "<!doctype html><title>media</title>";
    for (;;) {
      int client = accept(fd, nullptr, nullptr);
      if (client < 0) break;
      char buf[1024];
      const auto n = read(client, buf, sizeof(buf));
      std::string request(buf, n > 0 ? n : 0);
      if (request.starts_with("GET /redirect ")) {
        const char redirect[] = "HTTP/1.1 302 Found\r\nLocation: /blocked\r\nConnection: close\r\n\r\n";
        (void)write(client, redirect, sizeof(redirect) - 1);
      } else {
        if (request.starts_with("GET /blocked ")) ++g_blocked_hits;
        (void)write(client, resp, sizeof(resp) - 1);
      }
      close(client);
    }
  }).detach();
  return port;
}

static double Now() { return [[NSProcessInfo processInfo] systemUptime]; }

static ne_string_view View(const char* s) { return {s, strlen(s)}; }
static std::string Str(ne_string_view v) { return v.data ? std::string(v.data, v.length) : ""; }

static void Check(bool ok, const char* what, const std::string& detail = "") {
  printf("%s %s %s\n", ok ? "PASS" : "FAIL", what, detail.c_str());
  fflush(stdout);
  if (!ok) g_failures++;
}

static void OnFrame(void*, const ne_frame* frame) {
  if (g_first_frame_s < 0) g_first_frame_s = Now() - g_start_s;
  g_frames++;
  g_surface_kind = frame->kind;
  if (frame->kind == NE_SURFACE_IOSURFACE) {
    g_frame_w = IOSurfaceGetWidth((IOSurfaceRef)frame->surface);
    g_frame_h = IOSurfaceGetHeight((IOSurfaceRef)frame->surface);
  } else if (frame->kind == NE_SURFACE_CA_CONTEXT) {
    g_ca_context_id = (uint32_t)(uintptr_t)frame->surface;
    g_frame_w = frame->pixel_width;
    g_frame_h = frame->pixel_height;
  }
  if (g_last_frame) ne_tab_release_frame(g_tab, g_last_frame);
  g_last_frame = frame->frame_id;
}

static void OnSnapshot(void*, ne_status status, const uint8_t* bgra, int32_t width, int32_t height, double /*scale*/) {
  g_snap_calls++;
  g_snap_status = status;
  g_snap_w = width;
  g_snap_h = height;
  g_snap_has_pixels = bgra != nullptr && width > 0 && height > 0;
}

static void OnRequest(void*, const ne_ui_request* request) {
  std::string line = std::to_string(request->kind) + ":" + Str(request->message) + "|" + Str(request->detail);
  g_requests.push_back(line);
  ne_ui_response response = {sizeof(ne_ui_response)};
  // Answer from a later run-loop turn, as a gpui dialog would.
  ne_request_id id = request->id;
  int kind = request->kind;
  bool allow = kind != NE_UI_PERMISSION || g_allow_permission;
  bool remember = kind == NE_UI_PERMISSION && g_remember_permission;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
    ne_ui_response r = {sizeof(ne_ui_response)};
    r.accept = allow;
    r.remember = remember;
    const char* text = "typed";
    r.text = View(text);
    ne_ui_respond(g_app, id, &r);
  });
  (void)response;
}

static ne_tab* g_private_tabs[3];
static ne_profile* g_private_profiles[3];
static ne_window* g_private_windows[3];
static bool g_private_ready[3];
static bool g_blocked_page[3];

static void OnNav(void*, ne_tab* tab, ne_string_view url, ne_string_view title, bool loading, bool, bool) {
  for (int i = 0; i < 3; ++i) {
    if (tab == g_private_tabs[i]) {
      g_blocked_page[i] = Str(title) == "Page blocked";
      g_private_ready[i] = !loading && Str(title) == "media";
      return;
    }
  }
  g_title = Str(title);
}

static std::string g_eval;
static void OnEval(void*, ne_status status, const char* json) { g_eval = json ? json : "(null)"; }
static int g_gone_calls;
static ne_status g_gone_status;
static void OnGone(void*, ne_status status, const char*) { g_gone_calls++; g_gone_status = status; }

static void Step(int n);

static void After(double seconds, int n) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ Step(n); });
}

static void Step(int n) {
  switch (n) {
    case 0: {  // Wait for frames.
      const int min_frames = (g_surface_kind == NE_SURFACE_CA_CONTEXT) ? 1 : 10;
      if ((g_frames < min_frames || g_title != "smoke") && Now() - g_start_s < 20) { After(0.1, 0); return; }
      Check(g_frames >= min_frames && g_frame_w > 0 && g_frame_h > 0, "frames-arrive",
            "frames=" + std::to_string(g_frames) + " first_after_s=" + std::to_string(g_first_frame_s) +
            " kind=" + std::to_string(g_surface_kind) + " ctx=" + std::to_string(g_ca_context_id) +
            " size=" + std::to_string(g_frame_w) + "x" + std::to_string(g_frame_h));
      Check(g_title == "smoke", "title-callback", "title=" + g_title);
      ne_tab_snapshot(g_tab, 4, OnSnapshot, nullptr);
      // Frame rate: in RemoteCA mode Viz suppresses unchanged CAContextID IPCs
      // (updates flow GPU -> WindowServer directly), so measure rAF cadence in
      // the renderer; in IOSurface mode also count delivered IOSurface frames.
      g_frames = 0;
      ne_tab_eval(g_tab, View(
          "window.__raf = 0; window.__rafStop = false;"
          "(function tick(){ if (!window.__rafStop) { window.__raf++; requestAnimationFrame(tick); } })(); 1"),
          NE_EVAL_TEST, OnEval, nullptr);
      After(1.5, 1);
      return;
    }
    case 1:
      ne_tab_eval(g_tab, View("window.__rafStop = true; window.__raf"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.25, 27);
      return;
    case 27: {
      int raf = atoi(g_eval.c_str());
      if (g_surface_kind == NE_SURFACE_CA_CONTEXT) {
        Check(g_ca_context_id != 0 && raf >= 40, "frame-rate",
              "ctx=" + std::to_string(g_ca_context_id) + " raf_in_1.5s=" + std::to_string(raf));
      } else {
        Check(g_frames >= 45 && raf >= 40, "frame-rate",
              "frames_in_1.5s=" + std::to_string(g_frames) + " raf_in_1.5s=" + std::to_string(raf));
      }
      Check(g_snap_calls == 1 && g_snap_status == NE_OK && g_snap_has_pixels,
            "snapshot", "calls=" + std::to_string(g_snap_calls) + " status=" + std::to_string(g_snap_status) +
            " size=" + std::to_string(g_snap_w) + "x" + std::to_string(g_snap_h));
      // Verify hidden-tab suspension: hiding the tab stops rAF; showing resumes it.
      ne_tab_set_visible(g_tab, false);
      ne_tab_eval(g_tab, View(
          "window.__hraf = 0; window.__hrafStop = false;"
          "(function tick(){ if (!window.__hrafStop) { window.__hraf++; requestAnimationFrame(tick); } })(); 1"),
          NE_EVAL_TEST, OnEval, nullptr);
      After(0.6, 28);
      return;
    }
    case 28:
      ne_tab_eval(g_tab, View("window.__hrafStop = true; document.visibilityState + ':' + window.__hraf"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.25, 29);
      return;
    case 29:
      Check(g_eval == "\"hidden:0\"" || g_eval == "\"hidden:1\"", "hidden-suspends-raf", g_eval);
      ne_tab_set_visible(g_tab, true);
      ne_tab_eval(g_tab, View("document.title + ':' + (1+2)"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.5, 2);
      return;
    case 2:
      Check(g_eval == "\"smoke:3\"", "eval", g_eval);
      ne_tab_eval(g_tab, View("String([alert('hello'), confirm('sure?'), prompt('name?', 'x')])"), NE_EVAL_TEST, OnEval, nullptr);
      After(1.5, 3);
      return;
    case 3:
      Check(g_requests.size() >= 3 && g_requests[0] == "1:hello|" && g_requests[1] == "2:sure?|" && g_requests[2] == "3:name?|x",
            "js-dialogs-as-data", g_requests.empty() ? "" : g_requests[0] + " " + (g_requests.size() > 2 ? g_requests[2] : ""));
      Check(g_eval == "\",true,typed\"", "js-dialog-answers", g_eval);
      g_requests.clear();
      ne_tab_eval(g_tab, View("Notification.requestPermission().then(r => window.perm = r); 1"), NE_EVAL_TEST, OnEval, nullptr);
      After(1.5, 4);
      return;
    case 4:
      Check(!g_requests.empty() && g_requests[0].rfind("5:", 0) == 0, "permission-as-data", g_requests.empty() ? "none" : g_requests[0]);
      // Typing into a field through ne_tab_send_input.
      ne_tab_set_focus(g_tab, true);
      ne_tab_eval(g_tab, View("document.querySelector('input').focus(); 1"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.3, 5);
      return;
    case 5: {
      const char* keys[] = {"h", "i"};
      unsigned short codes[] = {4, 34};  // kVK_ANSI_H, kVK_ANSI_I
      for (int i = 0; i < 2; ++i) {
        ne_input_event e = {sizeof(ne_input_event)};
        e.kind = NE_INPUT_KEY_DOWN;
        e.native_key_code = codes[i];
        e.text = View(keys[i]);
        ne_tab_send_input(g_tab, &e);
        e.kind = NE_INPUT_KEY_UP;
        ne_tab_send_input(g_tab, &e);
      }
      // A click at the button, which counts clicks.
      ne_input_event m = {sizeof(ne_input_event)};
      m.x = 30; m.y = 80; m.click_count = 1; m.kind = NE_INPUT_MOUSE_MOVE; ne_tab_send_input(g_tab, &m);
      m.kind = NE_INPUT_MOUSE_DOWN; ne_tab_send_input(g_tab, &m);
      m.kind = NE_INPUT_MOUSE_UP; ne_tab_send_input(g_tab, &m);
      // A compositor scroll can move the button before the click reaches Blink.
      After(0.25, 44);
      return;
    }
    case 44: {
      ne_input_event w = {sizeof(ne_input_event)};
      w.kind = NE_INPUT_WHEEL; w.x = 100; w.y = 300; w.delta_y = -400; w.precise = true;
      ne_tab_send_input(g_tab, &w);
      After(0.8, 6);
      return;
    }
    case 6:
      ne_tab_eval(g_tab, View("document.querySelector('input').value + '|' + window.clicks + '|' + Math.round(scrollY) + '|' + window.perm"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.4, 7);
      return;
    case 7: {
      Check(g_eval.rfind("\"hi|1|", 0) == 0, "input-keys-click", g_eval);
      const auto end = g_eval.rfind('|');
      const auto start = g_eval.rfind('|', end - 1);
      Check(end != std::string::npos && start != std::string::npos &&
            std::atoi(g_eval.substr(start + 1, end - start - 1).c_str()) > 0,
            "input-wheel", g_eval);
      Check(g_eval.find("|denied\"") != std::string::npos, "permission-answer", g_eval);
      // A tab that plays sound. Closing it used to crash: the closing
      // WebContents reported its audio stopping to the half-destroyed Tab
      // (October 21, 2026, a Twitch tab).
      const char* audio =
          "data:text/html,<title>audio</title><script>"
          "window.ctx = new AudioContext(); const o = ctx.createOscillator(); const g = ctx.createGain();"
          "g.gain.value = 0.2; o.connect(g).connect(ctx.destination); o.start();</script>";
      ne_tab_config audio_config = {sizeof(ne_tab_config)};
      audio_config.url = View(audio);
      ne_tab_create(g_window, &audio_config, &g_audio_tab);
      ne_tab_set_view_size(g_audio_tab, 400, 300, 2);
      After(2.0, 8);
      return;
    }
    case 8:
      g_eval.clear();
      ne_tab_eval(g_audio_tab, View("window.ctx.state + '|' + (window.ctx.currentTime > 0.5)"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.4, 9);
      return;
    case 9:
      Check(g_eval == "\"running|true\"", "audio-plays", g_eval);
      ne_tab_close(g_audio_tab);
      g_audio_tab = nullptr;
      After(0.5, 10);
      return;
    case 10:
      Check(true, "close-audible-tab");
      // A drop-shadow filter animating between colours in different colour
      // spaces (rgb and oklch). Blink's filter list didn't bring the two
      // colours into one space, which a development build's DCHECK stops
      // the renderer on (October 21, 2026: delta.dev crashed every load).
      {
        const char* shadow =
            "data:text/html,<title>shadow</title><style>"
            "div{width:80px;height:80px;background:teal;animation:a .3s linear infinite alternate}"
            "@keyframes a{from{filter:drop-shadow(0 0 4px rgb(255 0 0))}to{filter:drop-shadow(0 0 8px oklch(70%25 0.2 30))}}"
            "</style><div></div>";
        ne_tab_load(g_tab, View(shadow));
      }
      After(1.5, 11);
      return;
    case 11:
      g_eval = "(none)";
      ne_tab_eval(g_tab, View("document.title + ':' + getComputedStyle(document.querySelector('div')).filter.slice(0, 11)"), NE_EVAL_TEST, OnEval, nullptr);
      After(1.0, 12);
      return;
    case 12:
      Check(g_eval == "\"shadow:drop-shadow\"", "drop-shadow-colour-spaces", g_eval);
      // A page that requires Trusted Types (as Gmail does): the app's world
      // has a policy of its own, so its scripts may still set innerHTML.
      ne_tab_load(g_tab, View("data:text/html,<meta http-equiv=\"Content-Security-Policy\" content=\"require-trusted-types-for 'script'\"><title>tt</title><p>page</p>"));
      After(1.0, 13);
      return;
    case 13:
      g_eval = "(none)";
      ne_tab_eval_in_frame(g_tab, 0, View("try { document.body.innerHTML = '<b>app</b>'; document.body.textContent } catch (e) { String(e) }"), NE_WORLD_APP, OnEval, nullptr);
      After(0.5, 14);
      return;
    case 14:
      Check(g_eval == "\"app\"", "app-world-trusted-types", g_eval);
      // An SVG shape animating opacity with scale: some of its properties
      // composited, others not, which a development build's DCHECK stopped
      // the renderer on (October 22, 2026: dpm.lol crashed every visit).
      {
        const char* svg =
            "data:text/html,<title>svg</title><style>"
            "rect{animation:a .6s ease-in-out infinite alternate;transform-origin:center;transform-box:fill-box}"
            "@keyframes a{from{opacity:.2;scale:.6}to{opacity:1;scale:1}}"
            "</style><svg width=200 height=200><rect x=20 y=20 width=60 height=60 fill=teal></rect><rect x=110 y=20 width=60 height=60 fill=teal style=\"animation-delay:.2s\"></rect></svg>";
        ne_tab_load(g_tab, View(svg));
      }
      After(2.0, 16);
      return;
    case 16:
      g_eval = "(none)";
      ne_tab_eval(g_tab, View("document.title + ':' + document.getAnimations().length"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.5, 17);
      return;
    case 17:
      Check(g_eval == "\"svg:2\"", "svg-mixed-compositor-properties", g_eval);
      // getUserMedia / CheckMediaAccessPermission on a secure loopback origin:
      // denied -> NotAllowedError (not NotSupportedError); allowed & remembered
      // -> live audio track, device labels exposed, second call skips prompt,
      // and audio+video asks only for VideoCapture.
      g_http_port = StartLocalServer();
      Check(g_http_port != 0, "media-local-server", "port=" + std::to_string(g_http_port));
      {
        std::string url = "http://127.0.0.1:" + std::to_string(g_http_port) + "/media";
        ne_tab_load(g_tab, View(url.c_str()));
      }
      After(1.0, 18);
      return;
    case 18:
      g_requests.clear();
      g_allow_permission = false;
      g_remember_permission = false;
      ne_tab_eval(g_tab, View(
          "window.mediaRes = 'pending';"
          "navigator.mediaDevices.getUserMedia({ audio: true })"
          "  .then(s => { s.getTracks().forEach(t => t.stop()); window.mediaRes = 'unexpected-ok'; })"
          "  .catch(e => { window.mediaRes = e.name; }); 1"),
          NE_EVAL_TEST, OnEval, nullptr);
      After(1.0, 19);
      return;
    case 19:
      g_eval = "(none)";
      ne_tab_eval(g_tab, View("window.mediaRes"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.4, 20);
      return;
    case 20:
      Check(!g_requests.empty() && g_requests[0] == "5:|AudioCapture",
            "media-audio-prompt", g_requests.empty() ? "none" : g_requests[0]);
      Check(g_eval == "\"NotAllowedError\"", "media-audio-denied", g_eval);
      g_requests.clear();
      g_allow_permission = true;
      g_remember_permission = true;
      ne_tab_eval(g_tab, View(
          "window.mediaRes = 'pending';"
          "(async () => {"
          "  try {"
          "    const s = await navigator.mediaDevices.getUserMedia({ audio: true });"
          "    const track = s.getAudioTracks()[0];"
          "    const state = track ? track.readyState : 'none';"
          "    const perm = (await navigator.permissions.query({ name: 'microphone' })).state;"
          "    const devs = await navigator.mediaDevices.enumerateDevices();"
          "    const labeled = devs.some(d => d.kind === 'audioinput' && d.label.length > 0);"
          "    s.getTracks().forEach(t => t.stop());"
          "    window.mediaRes = state + '|' + perm + '|' + labeled;"
          "  } catch (e) { window.mediaRes = 'err:' + e.name + ':' + e.message; }"
          "})(); 1"),
          NE_EVAL_TEST, OnEval, nullptr);
      After(1.2, 21);
      return;
    case 21:
      g_eval = "(none)";
      ne_tab_eval(g_tab, View("window.mediaRes"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.4, 22);
      return;
    case 22:
      Check(g_requests.size() == 1 && g_requests[0] == "5:|AudioCapture",
            "media-audio-allow-prompt", g_requests.empty() ? "none" : g_requests[0]);
      Check(g_eval == "\"live|granted|true\"", "media-audio-granted-and-labels", g_eval);
      // Remembered audio skips prompt; adding video asks only for VideoCapture.
      g_requests.clear();
      ne_tab_eval(g_tab, View(
          "window.mediaRes = 'pending';"
          "(async () => {"
          "  try {"
          "    const s1 = await navigator.mediaDevices.getUserMedia({ audio: true });"
          "    const a1 = s1.getAudioTracks().length;"
          "    s1.getTracks().forEach(t => t.stop());"
          "    const s2 = await navigator.mediaDevices.getUserMedia({ audio: true, video: true });"
          "    const av = s2.getAudioTracks().length + ':' + s2.getVideoTracks().length;"
          "    s2.getTracks().forEach(t => t.stop());"
          "    window.mediaRes = a1 + '|' + av;"
          "  } catch (e) { window.mediaRes = 'err:' + e.name + ':' + e.message; }"
          "})(); 1"),
          NE_EVAL_TEST, OnEval, nullptr);
      After(1.2, 23);
      return;
    case 23:
      g_eval = "(none)";
      ne_tab_eval(g_tab, View("window.mediaRes"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.4, 24);
      return;
    case 24:
      Check(g_requests.size() == 1 && g_requests[0] == "5:|VideoCapture",
            "media-video-only-new-prompt",
            "count=" + std::to_string(g_requests.size()) +
                (g_requests.empty() ? "" : " " + g_requests[0]));
      Check(g_eval == "\"1|1:1\"", "media-audio-remembered-and-video", g_eval);
      // Chrome-aligned defaults: clipboard-write, persistent-storage and
      // screen-wake-lock auto-grant with no prompt; clipboard-read stays prompt.
      g_requests.clear();
      ne_tab_eval(g_tab, View(
          "window.permDefaults = 'pending';"
          "(async () => {"
          "  const cw = (await navigator.permissions.query({ name: 'clipboard-write' })).state;"
          "  const cr = (await navigator.permissions.query({ name: 'clipboard-read' })).state;"
          "  const ps = (await navigator.permissions.query({ name: 'persistent-storage' })).state;"
          "  const wl = (await navigator.permissions.query({ name: 'screen-wake-lock' })).state;"
          "  const persisted = await navigator.storage.persist();"
          "  window.permDefaults = cw + '|' + cr + '|' + ps + '|' + wl + '|' + persisted;"
          "})(); 1"),
          NE_EVAL_TEST, OnEval, nullptr);
      After(0.6, 25);
      return;
    case 25:
      g_eval = "(none)";
      ne_tab_eval(g_tab, View("window.permDefaults"), NE_EVAL_TEST, OnEval, nullptr);
      After(0.4, 26);
      return;
    case 26:
      Check(g_requests.empty(), "auto-grant-no-prompt",
            "count=" + std::to_string(g_requests.size()));
      Check(g_eval == "\"granted|prompt|granted|granted|true\"",
            "chrome-permission-defaults", g_eval);
      // Use the same local origin for all three contexts. Every write is
      // observed before the next context reads, so even two shared private
      // contexts would fail this check.
      g_eval.clear();
      ne_tab_eval(g_tab, View("document.cookie='scope=user'; localStorage.scope='user'; true"),
                  NE_EVAL_TEST, OnEval, nullptr);
      After(0.1, 37);
      return;
    case 37: {
      if (g_eval.empty()) { After(0.1, 37); return; }
      Check(g_eval == "true", "user-storage-setup", g_eval);
      for (int i = 0; i < 3; ++i) {
        auto* profile = ne_profile_private(g_app);
        Check(profile != nullptr, "private-profile-open");
        if (!profile) exit(1);
        g_private_profiles[i] = profile;
        ne_window_create(profile, nullptr, &g_private_windows[i]);
        std::string url = "http://127.0.0.1:" + std::to_string(g_http_port) + "/media";
        ne_tab_config config = {sizeof(ne_tab_config)};
        config.url = View(url.c_str());
        ne_tab_create(g_private_windows[i], &config, &g_private_tabs[i]);
      }
      After(0.1, 38);
      return;
    }
    case 38:
      if (!g_private_ready[0] || !g_private_ready[1] || !g_private_ready[2]) { After(0.1, 38); return; }
      g_eval.clear();
      ne_tab_eval(g_private_tabs[0], View(
          "const clean = !document.cookie && !localStorage.scope;"
          "document.cookie='scope=agent'; localStorage.scope='agent';"
          "clean && document.cookie==='scope=agent' && localStorage.scope==='agent'"),
          NE_EVAL_TEST, OnEval, nullptr);
      After(0.1, 39);
      return;
    case 39:
      if (g_eval.empty()) { After(0.1, 39); return; }
      Check(g_eval == "true", "agent-storage-separate-from-user", g_eval);
      g_eval.clear();
      ne_tab_eval(g_private_tabs[1], View("!document.cookie && !localStorage.scope"),
                  NE_EVAL_TEST, OnEval, nullptr);
      After(0.1, 40);
      return;
    case 40:
      if (g_eval.empty()) { After(0.1, 40); return; }
      Check(g_eval == "true", "second-chat-has-no-user-or-first-chat-storage", g_eval);
      g_eval.clear();
      ne_tab_eval(g_private_tabs[2], View("!document.cookie && !localStorage.scope"),
                  NE_EVAL_TEST, OnEval, nullptr);
      After(0.1, 42);
      return;
    case 42:
      if (g_eval.empty()) { After(0.1, 42); return; }
      Check(g_eval == "true", "local-storage-separate-from-agent-and-user", g_eval);
      g_eval.clear();
      ne_tab_eval(g_tab, View("document.cookie==='scope=user' && localStorage.scope==='user'"),
                  NE_EVAL_TEST, OnEval, nullptr);
      After(0.1, 41);
      return;
    case 41:
      if (g_eval.empty()) { After(0.1, 41); return; }
      Check(g_eval == "true", "user-storage-unchanged", g_eval);
      for (int i = 0; i < 2; ++i) {
        std::string dest = "http://127.0.0.1:" + std::to_string(g_http_port) +
                           (i == 0 ? "/blocked" : "/redirect");
        ne_tab_load(g_private_tabs[i], View(dest.c_str()));
      }
      After(0.5, 43);
      return;
    case 43:
      Check(g_blocked_page[0] && g_blocked_page[1], "blocked-page-explains-decision");
      Check(g_blocked_checks == 2 && g_blocked_hits == 0,
            "document-blocked-before-direct-and-redirected-request");
      Check(g_invalid_rejected, "invalid-revocation-component-rejected");
      if (!g_component.empty()) {
        Check(g_component_installed, "signed-revocations-installed");
        Check(g_duplicate_rejected, "duplicate-revocations-rejected");
      }
      for (int i = 0; i < 3; ++i) {
        ne_tab_close(g_private_tabs[i]);
        ne_window_destroy(g_private_windows[i]);
        ne_profile_close(g_private_profiles[i]);
      }
      // A script whose renderer goes away before it answers: `done` must
      // still be called once, with NE_ERR_GONE. Chromium drops such a
      // callback unrun, which left the app waiting out its timeout
      // (October 22, 2026, a renderer stuck in a debug-build heap check).
      // The renderer handles chrome://kill itself, in order on the frame's
      // pipe, so the script queued behind it never runs.
      g_gone_calls = 0;
      ne_tab_load(g_tab, View("chrome://kill"));
      ne_tab_eval_in_frame(g_tab, 0, View("1"), NE_WORLD_APP, OnGone, nullptr);
      After(1.5, 15);
      return;
    case 15: {
      Check(g_gone_calls == 1 && g_gone_status == NE_ERR_GONE, "eval-renderer-gone",
            "calls=" + std::to_string(g_gone_calls) + " status=" + std::to_string(g_gone_status));
      double t = Now();
      ne_window_destroy(g_window);
      ne_app_try_terminate(g_app, nullptr, nullptr);
      printf("shutdown_s=%.2f\n", Now() - t);
      printf("%s: %d failures\n", g_failures ? "FAIL" : "PASS", g_failures);
      fflush(stdout);
      exit(g_failures ? 1 : 0);
    }
  }
}

@interface Delegate : NSObject <NSApplicationDelegate>
@end

@implementation Delegate
- (void)applicationDidFinishLaunching:(NSNotification*)notification {
  g_start_s = Now();
  printf("engine %s, api %d\n", ne_chromium_version(), ne_api_version());
  std::string profile = std::string(getenv("TMPDIR") ?: "/tmp/") + "nl-engine-smoke-profile";
  const char* argv[] = {
      "--enable-logging=stderr", "--disable-audio-output",
      "--autoplay-policy=no-user-gesture-required",
      "--use-fake-device-for-media-stream",
      "--notolibra-allow-debug-urls"};
  ne_app_config config = {sizeof(ne_app_config)};
  config.api_version = NE_API_VERSION;
  config.user_data_dir = {profile.data(), profile.size()};
  config.argc = 5;
  config.argv = argv;
  double t = Now();
  ne_status status = ne_app_init(&config, &g_app);
  Check(status == NE_OK, "init", "status=" + std::to_string(status) + " init_s=" + std::to_string(Now() - t));
  if (status != NE_OK) exit(1);
  Check(ne_app_attach_run_loop(g_app) == NE_OK, "attach-run-loop");
  ne_ui_delegate delegate = {sizeof(ne_ui_delegate)};
  delegate.on_request = OnRequest;
  delegate.on_navigation_state = OnNav;
  ne_app_set_ui_delegate(g_app, &delegate);
  ne_app_set_request_filter(g_app, [](void*, const ne_request_info* request,
                                      ne_filter_response*) -> int32_t {
    if (Str(request->resource_type) == "document" &&
        Str(request->url).ends_with("/blocked")) {
      ++g_blocked_checks;
      return NE_FILTER_BLOCK;
    }
    return NE_FILTER_ALLOW;
  }, nullptr);
  const uint8_t invalid[] = {1, 2, 3};
  ne_app_update_crlset(g_app, invalid, sizeof(invalid),
                      [](uint32_t seq) { g_invalid_rejected = seq == 0; });
  if (getenv("LIBRA_SMOKE_CRLSET")) {
    g_component.resize(4 * 1024 * 1024);
    g_component.resize(fread(g_component.data(), 1, g_component.size(), stdin));
    Check(!g_component.empty(), "component-received");
    ne_app_update_crlset(g_app, g_component.data(), g_component.size(),
                        [](uint32_t seq) {
      printf("revocation sequence %u\n", seq);
      g_component_installed = seq > 0;
      ne_app_update_crlset(g_app, g_component.data(), g_component.size(),
                          [](uint32_t next) { g_duplicate_rejected = next == 0; });
    });
  }
  ne_profile_open(g_app, View("Default"), [](void*, ne_status status, ne_profile* profile) {
    Check(status == NE_OK && profile, "profile-open");
    ne_window_create(profile, nullptr, &g_window);
    const char* html =
        "data:text/html,<title>smoke</title><style>@keyframes s{to{transform:rotate(360deg)}}"
        "div{width:80px;height:80px;background:teal;animation:s 1s linear infinite}</style>"
        "<input><button onclick='window.clicks=(window.clicks||0)+1' style='position:absolute;left:10px;top:70px;width:80px;height:30px'>b</button>"
        "<div style='margin-top:60px'></div><div style='height:3000px'></div><script>window.clicks=0</script>";
    ne_tab_config tab_config = {sizeof(ne_tab_config)};
    tab_config.url = View(html);
    ne_tab_create(g_window, &tab_config, &g_tab);
    ne_tab_set_view_size(g_tab, 800, 600, 2);
    ne_presenter presenter = {sizeof(ne_presenter)};
    presenter.on_frame = OnFrame;
    ne_tab_set_presenter(g_tab, &presenter);
    After(0.1, 0);
  }, nullptr);
}
@end

int main(int argc, const char** argv) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    Delegate* delegate = [[Delegate alloc] init];
    NSApp.delegate = delegate;
    // A hard stop, so a hang can't keep the check alive.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 90 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
      printf("FAIL timeout\n");
      exit(2);
    });
    [NSApp run];
  }
  return 0;
}
