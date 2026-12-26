// ui_http_backend.cpp - browser backend: talks to the local exe over HTTP.
//
// Compiled only for the wasm build. Requests must not block the render loop,
// so call() reports failure immediately and call_async() uses an EM_JS fetch
// wrapper that invokes a C callback on completion. Events are polled from
// /api/events on a timer (poll()).
#include "ui_backend.hpp"

#ifdef __EMSCRIPTEN__

#include <emscripten.h>

#include <cstdint>
#include <map>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "fs_json.hpp"
#include "ui_dom.hpp"

namespace fs {
namespace ui {

namespace {

// JS side: pending XHR/fetch callbacks keyed by an integer id.
// __fsApiFetch(id, url, method, bodyPtr) starts the request and, on completion,
// calls Module._fs_api_done(id, okFlag, bodyPtr).
EM_JS(void, fs_api_fetch, (int id, const char* url, const char* method,
                           const char* body), {
  var u = UTF8ToString(url), m = UTF8ToString(method), b = UTF8ToString(body);
  fetch(u, {
    method: m,
    headers: { 'Content-Type': 'application/json' },
    body: (m === 'GET' || m === 'HEAD') ? undefined : b,
  }).then(function (r) { return r.text(); })
    .then(function (text) {
      var len = lengthBytesUTF8(text) + 1;
      var ptr = _malloc(len);
      stringToUTF8(text, ptr, len);
      Module._fs_api_done(id, 1, ptr);
      _free(ptr);
    })
    .catch(function () {
      Module._fs_api_done(id, 0, 0);
    });
});

std::map<int, BackendDone>* g_pending = nullptr;
int g_seq = 0;
IUiBackend* g_backend = nullptr;  // the platform backend (diagnostics)

}  // namespace

// NOTHING HERE THROWS. This runs inside a JS promise callback, and the wasm
// build is compiled with -fignore-exceptions (try/catch is deleted), so a
// throw would cross into JS as an uncaught CppException and the page would
// paint its fatal box over a working UI. jsonutil::parse returns a bool.
extern "C" EMSCRIPTEN_KEEPALIVE void fs_api_done(int id, int ok, const char* body) {
  if (!g_pending) return;
  std::map<int, BackendDone>::iterator it = g_pending->find(id);
  if (it == g_pending->end()) return;
  BackendDone done = it->second;
  g_pending->erase(it);
  BackendResult r;
  r.ok = ok != 0;
  if (!body || !*body) {
    r.ok = false;
    r.code = "network";
    r.message = "request failed";
    if (done) done(r);
    return;
  }
  Json j;
  if (!jsonutil::parse(body, &j)) {
    r.ok = false;
    r.code = "parse";
    r.message = "bad response";
    if (done) done(r);
    return;
  }
  if (j.is_object() && j.contains("ok")) {
    // /api/call shape
    r.ok = jsonutil::get<bool>(j, "ok", false);
    r.data = j.contains("data") ? j["data"] : Json::object();
    r.code = jsonutil::get<std::string>(j, "code", "");
    r.message = jsonutil::get<std::string>(j, "message", "");
  } else {
    // raw payload (e.g. /api/events)
    r.ok = true;
    r.data = j;
  }
  if (done) done(r);
}

// ---- Server-Sent Events client -------------------------------------------
// The browser throttles timers in background/occluded tabs to ~1 Hz, so a
// polling UI drains slower than a fast model emits and the reply is still
// catching up after generation finished. EventSource has no timer: the server
// pushes each delta the moment it exists.
EM_JS(void, fs_api_sse_open, (const char* url), {
  var u = UTF8ToString(url);
  if (globalThis.__fsSse) { try { globalThis.__fsSse.close(); } catch (e) {} }
  if (typeof EventSource === 'undefined') return;
  var es = new EventSource(u);
  globalThis.__fsSse = es;
  es.onmessage = function (ev) {
    var text = ev.data;
    if (!text) return;
    // "The server is moving" is a PAGE-level concern: the app cannot act on it
    // (its own socket is about to die), but the page can follow the new port.
    // Handled here, before the frame reaches the app.
    try {
      var f = JSON.parse(text);
      if (f && f.event === 'server.moved' && window.__fsServerMoved) {
        window.__fsServerMoved(f.payload && f.payload.port);
      }
    } catch (e) {}
    var len = lengthBytesUTF8(text) + 1;
    var ptr = _malloc(len);
    stringToUTF8(text, ptr, len);
    Module._fs_api_sse_event(ptr);
    _free(ptr);
  };
  es.onerror = function () {
    // EventSource reconnects on its own while the server is briefly away (a
    // rebind). Only when it gives up for good (CLOSED) does the page need to say
    // something - typically because the server moved to another port and the
    // "moved" frame never arrived.
    if (es.readyState === 2 && window.__fsConnLost) {
      window.__fsConnLost();
    }
  };
});

EM_JS(void, fs_api_sse_close, (), {
  if (globalThis.__fsSse) {
    try { globalThis.__fsSse.close(); } catch (e) {}
    globalThis.__fsSse = null;
  }
});

// Build the stream URL. EventSource cannot set request headers, so the token
// the page keeps for fetch() has no way to reach /api/stream that way - the
// remote page's stream was rejected with 401 and the SSE error handler reported
// a dead connection right after startup. The server accepts ?token= on that one
// endpoint for exactly this reason.
EM_JS(void, fs_api_sse_url, (const char* base, char* out, int cap), {
  var url = UTF8ToString(base);
  try {
    var t = (typeof window.__fsToken === 'function') ? window.__fsToken() : '';
    if (t) url += (url.indexOf('?') >= 0 ? '&' : '?') + 'token=' + encodeURIComponent(t);
  } catch (e) {}
  stringToUTF8(url, out, cap);
});

// One SSE frame, dispatched to the UI subscribers. Same shape as one element of
// the polling response, so the app side does not care which transport is used.
// (Defined after HttpBackend: it needs the complete type.)
extern "C" EMSCRIPTEN_KEEPALIVE void fs_api_sse_event(const char* json);

class HttpBackend : public IUiBackend {
 public:
  HttpBackend() {
    g_pending = &pending_;
    last_event_id_ = 0;
  }
  ~HttpBackend() override {
    if (g_pending == &pending_) g_pending = nullptr;
  }

  // Feed one SSE frame to the subscribers (called from JS).
  void deliver_event(const Json& ev) {
    std::string name = jsonutil::get<std::string>(ev, "event", "");
    Json payload = ev.contains("payload") ? ev["payload"] : Json::object();
    if (ev.contains("id")) {
      last_event_id_ = jsonutil::get_int(ev, "id", last_event_id_);
    }
    ++delivered_;
    for (size_t k = 0; k < subs_.size(); ++k) {
      if (subs_[k]) subs_[k](name, payload);
    }
  }

  // Synchronous path is unavailable in the browser (would block the UI).
  BackendResult call(const std::string& method, const Json& args) override {
    BackendResult r;
    r.ok = false;
    r.code = "async-required";
    r.message = "use call_async in the browser build (" + method + ")";
    return r;
  }

  void call_async(const std::string& method, const Json& args, BackendDone done) override {
    Json body = Json::object();
    body["method"] = method;
    body["args"] = args;
    int id = ++g_seq;
    pending_[id] = done;
    fs_api_fetch(id, "/api/call", "POST", dump_safe(body).c_str());
  }

  std::function<void()> subscribe(BackendEvent fn) override {
    subs_.push_back(fn);
    size_t id = subs_.size() - 1;
    return [this, id]() {
      if (id < subs_.size()) subs_[id] = nullptr;
    };
  }

  // The event channel is a server push (SSE), opened once. poll() is still
  // called by the app's pump timer, but it only has to make sure the stream is
  // OPEN - it never fetches events. Browsers throttle timers in occluded tabs
  // to ~1 Hz, so a polling UI fell behind a fast model and the reply was still
  // being painted after generation had finished; a held-open response has no
  // timer to throttle.
  void poll() override {
    if (!sse_started_) {
      sse_started_ = true;
      char url[512];
      fs_api_sse_url("/api/stream", url, static_cast<int>(sizeof(url)));
      fs_api_sse_open(url);
    }
  }
  // diagnostics (debug export)
  int subscriber_count() const { return static_cast<int>(subs_.size()); }
  int64_t last_event_id() const { return last_event_id_; }
  int delivered() const { return delivered_; }

  // The page's login flow can finish AFTER this stream opened (the first pump
  // tick runs while the password gate is still up). That attempt carried no
  // token, was answered 401, and EventSource keeps retrying the SAME url - so a
  // remote page stayed offline after a successful login. The page calls
  // fs_api_sse_reopen() once a token exists: close and reopen with it.
  void reopen_stream() {
    sse_started_ = false;
    poll();
  }

 private:
  std::map<int, BackendDone> pending_;
  std::vector<BackendEvent> subs_;
  int64_t last_event_id_ = 0;
  int delivered_ = 0;
  bool sse_started_ = false;
};

// The page's login flow can finish AFTER the backend opened its stream (the
// stream is opened by the first pump tick, which runs while the password gate is
// still up). That first attempt carried no token, was answered 401, and
// EventSource keeps retrying the SAME url - so a remote page stayed offline
// after a successful login. The page calls this once a token exists: close and
// reopen with the token in the query string.
extern "C" EMSCRIPTEN_KEEPALIVE void fs_api_sse_reopen() {
  if (!g_backend) return;
  HttpBackend* b = static_cast<HttpBackend*>(g_backend);
  fs_api_sse_close();
  b->reopen_stream();
}

// One SSE frame, parsed and dispatched. NOTHING HERE THROWS.
//
// This runs inside the EventSource onmessage handler, and the wasm build is
// compiled with -fignore-exceptions: a try/catch here would be deleted by the
// compiler, and a throw would cross into JS as an uncaught CppException - which
// is exactly the "FlashSight startup error: C++ exception" box that covered a
// working UI. jsonutil::parse reports failure with a bool instead, so a bad
// frame is simply dropped.
extern "C" EMSCRIPTEN_KEEPALIVE void fs_api_sse_event(const char* json) {
  if (!g_backend || !json) return;
  Json j;
  if (!jsonutil::parse(json, &j)) return;
  static_cast<HttpBackend*>(g_backend)->deliver_event(j);
}

IDom* make_platform_dom();  // ui_dom_wasm.cpp

// Factory used by the wasm entry point.
IUiBackend* make_platform_backend() {
  g_backend = new HttpBackend();
  return g_backend;
}

// diagnostics (debug export): subscriber count / delivered events / last id
extern "C" EMSCRIPTEN_KEEPALIVE int fs_ui_backend_debug(int* last_id, int* delivered) {
  HttpBackend* hb = static_cast<HttpBackend*>(g_backend);
  if (!hb) return -1;
  if (last_id) *last_id = static_cast<int>(hb->last_event_id());
  if (delivered) *delivered = hb->delivered();
  return hb->subscriber_count();
}

}  // namespace ui
}  // namespace fs

#endif  // __EMSCRIPTEN__
