// ui_dom_webview.cpp - DOM Adapter over webview (native window + OS web engine).
//
// The fourth IDom backend:
//   * WasmDom     : emscripten/val.h in a browser tab (the Web build)
//   * NullDom     : no-op + call log (tests)
//   * WhaleDom    : WhaleUI's own C DOM (the WhaleUI desktop path)
//   * WebViewDom  : this file - webview (WebView2 / WebKitGTK / WKWebView)
//                   hosting the same HTML/CSS/JS the browser build uses
//
// ---------------------------------------------------------------------------
// WHY A SEPARATE ADAPTER (not the wasm one)
//
// WasmDom reaches the DOM through emscripten/val, which only exists inside an
// emscripten module. A desktop window is a plain C++ process, so every DOM
// operation crosses an engine boundary. webview offers exactly one useful
// primitive for that: `webview_eval(w, js)` (plus `webview_bind` for callbacks
// INTO C++). There is no synchronous "eval and return a value" - the JS side of
// a binding returns a Promise, and webview_eval returns nothing at all.
//
// That shapes the whole adapter:
//
//   1. NODE IDS ARE ALLOCATED IN C++. The JS glue stores every node in a table
//      under the id we hand it, so no call ever needs to return a value.
//
//   2. READS ARE MIRRORED. get_value(), is_focused(), scroll_top() and friends
//      must answer immediately, so the adapter keeps a mirror that is updated
//      (a) on every write we make and (b) by a `fs_ui_push` binding the JS side
//      calls when the USER changes something (input/change/focus/scroll). The
//      push is delivered before the event handler runs, so a handler that reads
//      get_value() sees the new value.
//
// Everything else is a one-way `webview_eval` call, exactly like the browser
// backend's EM_JS helpers - the JS bodies are the same code, retargeted.
// ---------------------------------------------------------------------------
#include "ui_dom.hpp"

#ifdef FS_UI_WEBVIEW

#include <webview.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "fs_json.hpp"
#include "fs_utf8.hpp"
#include "ui_vdom.hpp"  // bus() - the framework's handler registry

namespace fs {
namespace ui {

// Frameless-window support, implemented near the bottom of this file (after the
// glue) and used by WebViewDom itself. Declared at namespace scope because the
// host (ui_main_webview.cpp) has to apply the decoration BEFORE the DOM exists,
// so it cannot go through IDom.
bool webview_frameless_supported();
bool webview_frameless_default();
void webview_apply_frameless(webview_t w, bool on);
bool webview_window_is_maximized(webview_t w);
void webview_window_action(webview_t w, WindowAction a);
void webview_begin_window_move(webview_t w);

namespace {

#ifdef _WIN32
std::string wide_to_utf8_win(const std::wstring& w) {
  if (w.empty()) return std::string();
  int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(),
                                static_cast<int>(w.size()), nullptr, 0, nullptr,
                                nullptr);
  if (n <= 0) return std::string();
  std::string out(static_cast<size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        &out[0], n, nullptr, nullptr);
  return out;
}
#endif

std::string js_str(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  out += '"';
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  out += '"';
  return out;
}

// ---------------------------------------------------------------------------
// The JS side. One table + one dispatch function; the C++ adapter calls it
// through webview_eval with (op, node, node2, a, b).
//
// Installed through webview_init() rather than a one-shot eval: init scripts
// re-run after every navigation, so the glue survives the initial set_html.
// ---------------------------------------------------------------------------
const char* kGlueJs = R"JS(
(function () {
  if (globalThis.__fsDom) return;
  var S = {
    nodes: Object.create(null),   // id -> DOM node (id 1 = root)
    handlers: Object.create(null),// id -> { kind -> [eventName, listener] }
    outside: Object.create(null),  // popup node id -> element awaiting outside click
    // The element that was right-clicked. Menu items are buttons: focusing them
    // moved focus off the text field, so paste/cut/copy ran against <body>.
    ctxTarget: null
  };
  globalThis.__fsDom = S;

  // Batched dispatch: the C++ adapter appends one call per DOM write and flushes
  // the whole frame as ONE script. Per-call try/catch keeps one bad op from
  // cancelling the rest of the frame.
  globalThis.__fsDomTry = function (op, i, j, a, b) {
    try { globalThis.__fsDomCall(op, i, j, a, b); } catch (e) {}
  };
  // Batch ONE render's DOM writes into a single ExecuteScript. The ops are a
  // JSON array, not concatenated source: a bad op is caught individually and
  // cannot truncate the rest (the old source-concatenation batch silently
  // dropped the tail of a subtree). This is what keeps a 144-message / 900-tool
  // transcript from enqueueing tens of thousands of ExecuteScript calls and
  // wedging WebView2 (the system-wide freeze after a tab switch).
  globalThis.__fsDomBatch = function (ops) {
    for (var k = 0; k < ops.length; k++) {
      try { globalThis.__fsDomCall(ops[k][0], ops[k][1], ops[k][2],
                                   ops[k][3], ops[k][4]); } catch (e) {}
    }
  };

  // The browser's own context menu is a document-level default, so a per-node
  // contextmenu listener never fires on the parts of the page that have no
  // handler: right-clicking anywhere (including empty space) popped the
  // browser's "Back / Reload / Save as / Inspect" menu. Swallow it globally and
  // let the app draw its own menu everywhere - including over text fields, so
  // the menu is the same wherever you click (cut/copy/paste are provided by the
  // app's items, see exec_edit / pasteClipboard below).
  document.addEventListener('contextmenu', function (ev) {
    S.ctxTarget = ev.target;
    ev.preventDefault();
  }, true);

  // Middle-click belongs to the app, not to Chromium: its default is
  // scroll-to-pan, which over a tab strip reads as "middle click did something
  // weird to the page". Swallow both the press and the aux-click.
  document.addEventListener('mousedown', function (ev) {
    if (ev.button === 1) ev.preventDefault();
  }, true);
  document.addEventListener('auxclick', function (ev) {
    if (ev.button === 1) ev.preventDefault();
  }, true);

  // Text selection helpers. Both adapters need the same two questions: "is this
  // point inside the current selection?" (asked on contextmenu, to decide
  // whether the menu offers a styled copy) and "drop the selection" (asked when
  // the press landed outside it).
  globalThis.__fsSelectionAt = function (x, y) {
    try {
      var sel = window.getSelection ? window.getSelection() : null;
      if (!sel || sel.isCollapsed || sel.rangeCount === 0) return false;
      for (var i = 0; i < sel.rangeCount; ++i) {
        var rects = sel.getRangeAt(i).getClientRects();
        for (var r = 0; r < rects.length; ++r) {
          var b = rects[r];
          if (x >= b.left && x <= b.right && y >= b.top && y <= b.bottom) return true;
        }
      }
      return false;
    } catch (e) { return false; }
  };
  globalThis.__fsClearSelection = function () {
    try {
      var sel = window.getSelection ? window.getSelection() : null;
      if (sel && sel.removeAllRanges) sel.removeAllRanges();
    } catch (e) {}
  };

  // A vertical wheel over the tab strip scrolls it SIDEWAYS: the strip is the
  // only horizontally scrolling bar in the app, and a wheel is all most mice
  // have. Horizontal wheels / trackpads keep their native behaviour.
  document.addEventListener('wheel', function (ev) {
    var el = ev.target;
    while (el && el !== document.body &&
           !(el.classList && el.classList.contains('tabs-scroll'))) {
      el = el.parentElement;
    }
    if (!el || el === document.body) return;
    if (Math.abs(ev.deltaY) <= Math.abs(ev.deltaX)) return;
    el.scrollLeft += ev.deltaY;
    ev.preventDefault();
  }, { passive: false });

  // Node 1 is the ROOT (#fs-root). The host registers it from C++ in the
  // WebViewDom constructor, which runs right after webview_set_html() - the
  // navigation has not committed yet, so that eval lands in the pre-navigation
  // document (or is dropped before document-start scripts run). By the time the
  // real page exists, the table has no root at all: every append then targets a
  // null root, so the window stays empty while the event bindings are still
  // created on detached nodes (exactly the Linux/WebKitGTK blank window; on
  // WebView2 the eval happened to run after navigation).
  //
  // Resolve the root from the LIVE document instead of trusting the entry.
  // `root` ops still work, they are just no longer the only chance to set it.
  function rootNode() {
    var r = S.nodes[1];
    if (r && r.isConnected) return r;
    r = document.getElementById('fs-root') || document.body;
    if (r) { S.nodes[1] = r; r.__fsId = 1; }
    return r;
  }
  function N(i) {
    if (i === 1) return rootNode();
    return S.nodes[i] || null;
  }
  // Call a C++ binding. webview exposes bindings as plain JS functions taking
  // POSITIONAL arguments (it wraps them in a Promise internally), so `args`
  // must be spread - passing the array as one argument would deliver
  // `[[a,b,c]]` to the C side.
  function post(name, args) {
    var fn = globalThis[name];
    if (typeof fn !== 'function') return;
    try { fn.apply(null, args); } catch (e) {}
  }

  // ONE document-level dismissal dispatcher for ALL popups. The old design put
  // a listener on the document PER POPUP, which could never be removed once the
  // popup node was destroyed - and its closure kept the whole detached popup
  // subtree alive for the rest of the session. That is a slow leak that only
  // shows up after hours of use ("内存泄漏，界面卡死").
  document.addEventListener('mousedown', function (ev) {
    var t = ev.target;
    // Only the ANCHOR is exempt (the button that toggles the popup); exempting
    // the parent container swallowed presses on its siblings.
    if (t && t.closest && t.closest('.model-pick-btn, .model-btn-wrap, [data-keep-popup]')) {
      return;
    }
    var pending = [];
    for (var k in S.outside) {
      var el = S.outside[k];
      if (!el || !el.isConnected) { delete S.outside[k]; continue; }
      if (el.contains(t)) continue;   // a press inside this popup keeps it
      delete S.outside[k];
      pending.push(k);
    }
    if (!pending.length) return;
    // CLOSE AFTER THE PRESS COMPLETES. Closing on mousedown rebuilt the tree
    // before mouseup, so the click landed on <body>: the textarea lost focus and
    // the user needed a second click ("先失焦再点一次才关闭"). Deferring also
    // lets a click inside ANOTHER popup (e.g. a model row) run its own handler
    // before an unrelated popup is dismissed - the stale popup used to eat the
    // first click ("点两次才能选择模型").
    setTimeout(function () {
      for (var n = 0; n < pending.length; ++n) {
        var pop = S.nodes[pending[n]];
        if (!pop || !pop.isConnected) continue;
        var cb = pop.__fsOutCb;
        delete S.outside[pending[n]];
        if (cb) post('fs_ui_outside', [cb]);
      }
    }, 0);
  }, true);

  // Push state the C++ mirror needs. Called BEFORE the app handler runs.
  function push(what, id, v) { post('fs_ui_push', [what, id | 0, String(v == null ? '' : v)]); }

  // FOCUS IS FRAMEWORK STATE, not an app binding. The adapter's is_focused()
  // mirror never received a value because no page binds a focus event, so every
  // render wrote the state `value` back into the focused composer and moved the
  // caret to the end while a background turn was painting. Track it on the
  // document instead of per node, and only for real focus changes.
  document.addEventListener('focusin', function (ev) {
    var id = ev.target && ev.target.__fsId;
    if (id) push('focus', id, '1');
  }, true);
  document.addEventListener('focusout', function (ev) {
    var id = ev.target && ev.target.__fsId;
    if (id) push('focus', id, '0');
  }, true);

  // SCROLL IS FRAMEWORK STATE TOO. The C++ adapter reads scroll_top() from a
  // mirror, which used to be updated only for nodes with a bound scroll event -
  // so the side panel's scroll position always read back as 0. Capture every
  // scroll (scroll events do not bubble, hence the capture phase) and keep the
  // mirror current for the generic keyed-scroll restore.
  document.addEventListener('scroll', function (ev) {
    var el = ev.target;
    if (!el || !el.__fsId) return;
    var top = el.scrollTop | 0;
    var sh = el.scrollHeight | 0;
    var ch = el.clientHeight | 0;
    push('scroll', el.__fsId, top + '\x1f' + sh + '\x1f' + ch);
  }, true);

  // The text field an edit command (paste/cut/copy/select-all) belongs to. The
  // menu click moves focus to the menu, so `document.activeElement` is the wrong
  // element by then; the contextmenu target is the field the user right-clicked.
  function editTarget() {
    var t = S.ctxTarget;
    if (t && t.isConnected && (t.tagName === 'INPUT' || t.tagName === 'TEXTAREA' ||
                               t.isContentEditable)) {
      return t;
    }
    var a = document.activeElement;
    if (a && (a.tagName === 'INPUT' || a.tagName === 'TEXTAREA' || a.isContentEditable)) {
      return a;
    }
    return t && t.isConnected ? t : a;
  }

  var NAMES = ['click', 'input', 'change', 'keydown', 'keyenter', 'submit',
               'dblclick', 'contextmenu', 'scroll', 'mouseenter', 'mouseleave',
               'blur', 'auxclick', 'mousedown'];

  function eventValue(kind, el, evt) {
    var name = NAMES[kind] || 'click';
    if (name === 'keydown') return evt.key == null ? '' : String(evt.key);
    // A context menu has to open AT the pointer, so its value carries the
    // viewport coordinates. Sending the element's text (what every other event
    // does) gave the menu no position to open at.
    if (name === 'contextmenu') {
      // The third field says whether the press landed INSIDE the current text
      // selection: only then does the menu offer a styled "copy selection". A
      // press anywhere else DROPS the selection first, as in every native app.
      var inside = globalThis.__fsSelectionAt(evt.clientX, evt.clientY) ? 1 : 0;
      if (!inside) globalThis.__fsClearSelection();
      return String(evt.clientX | 0) + '\t' + String(evt.clientY | 0) + '\t' + inside;
    }
    // A markdown link reports its TARGET, not its label. The anchor carries
    // data-href and no real href (a real one would navigate the window away from
    // the session), so the click value has to come from the attribute.
    //
    // data-href is also the coordinate channel for a hit-tested control (the
    // colour wheel): when the attribute ends in `#xy`, the click position inside
    // the element is appended as `\t<x>\t<y>`, both 0..1.
    if (name === 'click' && evt && evt.target && evt.target.closest) {
      var a = evt.target.closest('[data-href]');
      if (a) {
        evt.preventDefault();
        var hv = a.getAttribute('data-href') || '';
        if (hv.slice(-3) === '#xy' && a.getBoundingClientRect) {
          var r = a.getBoundingClientRect();
          if (r.width > 0 && r.height > 0) {
            hv = hv.slice(0, -3) + '\t' +
                 ((evt.clientX - r.left) / r.width).toFixed(4) + '\t' +
                 ((evt.clientY - r.top) / r.height).toFixed(4);
          }
        }
        return hv;
      }
    }
    var t = el.tagName;
    if (t === 'INPUT' && (el.type === 'checkbox' || el.type === 'radio')) {
      return el.checked ? '1' : '0';
    }
    if (t === 'INPUT' || t === 'TEXTAREA' || t === 'SELECT') {
      return el.value == null ? '' : String(el.value);
    }
    return el.textContent || '';
  }

  function bind(id, kind, hid) {
    var el = N(id);
    if (!el) return;
    if (!S.handlers[id]) S.handlers[id] = {};
    var store = S.handlers[id];
    if (store[kind]) el.removeEventListener(store[kind][0], store[kind][1], false);
    var name = NAMES[kind] || 'click';
    var evName = (name === 'keyenter') ? 'keydown' : name;
    // IME: track composition explicitly. `isComposing` on the final input is not
    // reliable across WebView2/IME versions (some report true on commit); using
    // compositionend to push the committed value makes sure Enter and Chinese
    // text reach the app even then.
    if (name === 'input') {
      if (store['composition']) {
        el.removeEventListener('compositionstart', store['composition'][0], false);
        el.removeEventListener('compositionend', store['composition'][1], false);
      }
      var compStart = function () { el.__fsComposing = 1; };
      var compEnd = function () {
        el.__fsComposing = 0;
        var v = el.value == null ? '' : String(el.value);
        push('value', id, v);
        post('fs_ui_fire', [hid, v]);
      };
      el.addEventListener('compositionstart', compStart, false);
      el.addEventListener('compositionend', compEnd, false);
      store['composition'] = [compStart, compEnd];
    }
    var listener = function (evt) {
      if (name === 'input' && (evt.isComposing || el.__fsComposing)) return;
      if ((name === 'keydown' || name === 'keyenter') &&
          (evt.isComposing || el.__fsComposing)) {
        return;
      }
      // FRAMEWORK RULE: an activation event belongs to the INNERMOST element
      // that handles it. A button inside a clickable row (a card, a fold header)
      // runs its own handler and stops the event there; the row never sees the
      // press. This replaced per-control data-no-bubble marks.
      if (name === 'click' || name === 'dblclick' || name === 'contextmenu' ||
          name === 'auxclick') {
        evt.stopPropagation();
      }
      if (name === 'auxclick' && evt.button !== 1) return;
      if (name === 'keyenter') {
        // Enter-to-send is a per-element choice (data-enter-send).
        if (evt.key !== 'Enter') return;
        var mode = el.getAttribute && el.getAttribute('data-enter-send');
        var ctrl = evt.ctrlKey || evt.metaKey;
        if (mode === 'ctrlEnter') {
          if (!ctrl) return;
          evt.preventDefault();
        } else {
          if (evt.shiftKey || ctrl) return;
          evt.preventDefault();
        }
      }
      if (name === 'keydown') {
        // While the composer's completion menu is open, the app owns Tab and
        // the arrow keys. Otherwise the engine moves focus / scrolls before
        // the app can accept the highlighted suggestion.
        var k = evt.key == null ? '' : String(evt.key);
        var cap = el.getAttribute && el.getAttribute('data-keys-capture');
        if (cap && (k === 'Tab' || k === 'ArrowUp' || k === 'ArrowDown' ||
                    k === 'Escape')) {
          evt.preventDefault();
        }
      }
      if (name === 'input' || name === 'change') push('value', id, eventValue(kind, el, evt));
      if (name === 'focus') { push('focus', id, '1'); }
      if (name === 'blur') { push('focus', id, '0'); }
      post('fs_ui_fire', [hid, eventValue(kind, el, evt)]);
    };
    store[kind] = [evName, listener];
    el.addEventListener(evName, listener, false);
  }

  // Drag a divider. `axis` 0 = horizontal (side panel), 1 = vertical (drawer).
  // `sign` +1: dragging toward the panel grows it (side panel on the right),
  //         -1: dragging toward the panel shrinks it (nav rail on the left).
  function splitter(barId, panelId, cbName, cbId, axis, sign) {
    var bar = N(barId), panel = N(panelId);
    if (!bar) return;
    bar['__cb_' + cbName] = cbId;
    bar['__panel_' + cbName] = panel || null;
    // cbId 0 is an unbind (the panel node is gone): record the cleared state and
    // install nothing; an already installed listener self-disables in mousedown.
    if (!cbId || !panel) return;
    if (!bar['__init_' + cbName]) {
      bar['__init_' + cbName] = 1;
      bar.style.cursor = axis ? 'row-resize' : 'col-resize';
      bar.addEventListener('mousedown', function (down) {
        if (down.button !== 0) return;
        var cb = bar['__cb_' + cbName];
        var panel = bar['__panel_' + cbName];
        if (!cb || !panel) return;
        var t = down.target;
        if (t && t.classList && t.classList.contains('splitter-handle')) return;
        down.preventDefault();
        var start = axis ? down.clientY : down.clientX;
        var rect = panel.getBoundingClientRect();
        var startSize = axis ? rect.height : rect.width;
        var moved = false;
        function move(ev) {
          var d = (axis ? ev.clientY : ev.clientX) - start;
          if (!moved && Math.abs(d) > 3) moved = true;
          if (!moved) return;
          var size = startSize + sign * d;
          if (axis) {
            if (size < 120) size = 120;
            var maxH = Math.round(window.innerHeight * 0.85);
            if (size > maxH) size = maxH;
            panel.style.height = size + 'px';
          } else {
            if (size < 220) size = 220;
            if (size > 720) size = 720;
            panel.style.width = size + 'px';
            panel.style.flex = '0 0 auto';
          }
        }
        function up() {
          document.removeEventListener('mousemove', move);
          document.removeEventListener('mouseup', up);
          if (!moved) return;
          var swallow = function (ev) { ev.stopPropagation(); ev.preventDefault(); };
          document.addEventListener('click', swallow, true);
          setTimeout(function () { document.removeEventListener('click', swallow, true); }, 0);
          var size = parseInt(axis ? panel.style.height : panel.style.width, 10);
          if (isFinite(size)) post(cbName, [bar['__cb_' + cbName], size]);
        }
        document.addEventListener('mousemove', move);
        document.addEventListener('mouseup', up);
      });
    }
  }

  globalThis.__fsDomCall = function (op, i, j, a, b) {
    var el = N(i), el2 = N(j);
    switch (op) {
      case 'root':
        S.nodes[1] = document.getElementById('fs-root') || document.body;
        S.nodes[1].__fsId = 1;
        return;
      case 'create': {
        S.nodes[i] = document.createElement(a);
        S.nodes[i].__fsId = i;
        return;
      }
      case 'text':    S.nodes[i] = document.createTextNode(a); return;
      case 'append':
        if (el && el2) {
          for (var p = el; p; p = p.parentNode) if (p === el2) return;
          el.appendChild(el2);
        }
        return;
      case 'insertBefore': {
        if (!el || !el2) return;
        var anchor = parseInt(a, 10) || 0;
        var ref = anchor ? N(anchor) : null;
        if (!ref) { if (el.lastChild !== el2) el.appendChild(el2); return; }
        if (el2.nextSibling === ref) return;   // already in place
        el.insertBefore(el2, ref);
        return;
      }
      case 'remove':
        if (el) {
          if (el.parentNode) el.parentNode.removeChild(el);
          delete S.nodes[i];
          delete S.handlers[i];
          delete S.outside[i];
        }
        return;
      case 'clear':   if (el) el.innerHTML = ''; return;
      case 'textSet': if (el) el.textContent = a; return;
      case 'html':    if (el) el.innerHTML = a; return;
      case 'attr':
        if (!el) return;
        if (a === 'value') { el.value = b; push('value', i, b); }
        else if (a === 'checked') el.checked = (b === '1' || b === 'true');
        else if (a === 'disabled') el.disabled = (b === '1' || b === 'true');
        else el.setAttribute(a, b);
        return;
      case 'attrRemove':
        if (!el) return;
        if (a === 'value') { el.value = ''; push('value', i, ''); }
        else if (a === 'checked') el.checked = false;
        else el.removeAttribute(a);
        return;
      case 'style':
        if (!el) return;
        if (a.length > 2 && a[0] === '-' && a[1] === '-') el.style.setProperty(a, b);
        else el.style[a] = b;
        return;
      case 'visible': if (el) el.style.display = (a === '1') ? '' : 'none'; return;
      case 'bind':    bind(i, parseInt(a, 10), parseInt(b, 10)); return;
      case 'unbind': {
        var h = S.handlers[i];
        if (h && h[a]) {
          if (el) el.removeEventListener(h[a][0], h[a][1], false);
          delete h[a];
        }
        return;
      }
      case 'focus': if (el) { try { el.focus(); } catch (e) {} } return;
      // Apply the offset now AND once more in the frame's pre-paint callback.
      //
      // Unlike the browser build (EM_JS, one synchronous task), every call here
      // is a separate ExecuteScript round trip: the transcript patch and this
      // scroll are two different tasks, and the engine may paint the freshly
      // built page at scrollTop 0 in between - the "先到顶、再蹦到位置" report.
      // requestAnimationFrame runs after the patch but BEFORE that frame paints,
      // so the first painted frame is already at the remembered offset. It fires
      // even when the window is hidden; the immediate assignment stays as the
      // fallback for engines that skip rAF while minimized.
      case 'scrollTop': {
        if (!el) return;
        var t = parseInt(a, 10) || 0;
        el.style.scrollBehavior = 'auto';
        el.scrollTop = t;
        el.style.scrollBehavior = '';
        requestAnimationFrame(function () {
          el.style.scrollBehavior = 'auto';
          el.scrollTop = t;
          el.style.scrollBehavior = '';
        });
        return;
      }
      case 'scrollBottom': {
        if (!el) return;
        el.style.scrollBehavior = 'auto';
        el.scrollTop = el.scrollHeight;
        el.style.scrollBehavior = '';
        requestAnimationFrame(function () {
          el.style.scrollBehavior = 'auto';
          el.scrollTop = el.scrollHeight;
          el.style.scrollBehavior = '';
        });
        return;
      }
      // Put a node at the top of its scrollable ancestor (message anchoring on a
      // rebuilt transcript - see IDom::scroll_into_view).
      case 'scrollIntoView':
        if (!el) return;
        try { el.scrollIntoView({ block: 'start', behavior: 'auto' }); }
        catch (e) { try { el.scrollIntoView(true); } catch (e2) {} }
        return;
      // Scroll the nearest scrollable ancestor just enough to show `el`, with
      // ONE row of margin below. A keyboard list (the completion menu) needs
      // this: scrolling only when the row is already clipped means the last
      // visible row is always the one about to be lost, so the selection walks
      // off the bottom and the list looks frozen.
      case 'scrollItemIntoView': {
        if (!el) return;
        var box = el.parentElement;
        while (box && box !== document.body) {
          var oy = getComputedStyle(box).overflowY;
          if (oy === 'auto' || oy === 'scroll') break;
          box = box.parentElement;
        }
        if (!box || box === document.body) return;
        var itemH = el.offsetHeight || 0;
        var margin = itemH;
        var top = el.offsetTop;
        var bottom = top + itemH;
        if (top - margin < box.scrollTop) {
          box.scrollTop = Math.max(0, top - margin);
        } else if (bottom + margin > box.scrollTop + box.clientHeight) {
          box.scrollTop = bottom + margin - box.clientHeight;
        }
        return;
      }
      case 'scrollPin':
        if (!el) return;
        // `a` is an ENABLE flag ("1"), not a callback id: the host keeps one
        // pin callback. Treating it as an id left it at 0 and the listener
        // bailed out on its own guard.
        el.__fsPinCb = 1;
        if (el.__fsPinInit) return;
        el.__fsPinInit = 1;
        el.addEventListener('scroll', function () {
          var atBottom = el.scrollTop + el.clientHeight >= el.scrollHeight - 2;
          post('fs_ui_scroll_pin', [0, atBottom ? 1 : 0]);
        }, { passive: true });
        return;
      case 'scrollEdges':
        if (!el) return;
        el.__fsEdgeCb = 1;
        if (el.__fsEdgeInit) return;
        el.__fsEdgeInit = 1;
        el.addEventListener('scroll', function () {
          // 24 px, the same margin the wasm adapter uses: the older page starts
          // loading just before the very top, not only on the exact pixel row.
          var top = el.scrollTop <= 24;
          var bot = el.scrollTop + el.clientHeight >= el.scrollHeight - 2;
          post('fs_ui_scroll_edges', [0, top ? 1 : 0, bot ? 1 : 0]);
          // The mirror is keyed by NODE index: on_push() writes slots_[id] and
          // scroll_top(node) reads it back. Passing the CALLBACK id here wrote
          // the offset into an unrelated slot, so the host's copy of the scroll
          // position stayed at 0 - which made every tab switch save 0 and
          // restore 0 ("切回会话就跑到最上面").
          push('scroll', i, el.scrollTop + '\u001f' + el.scrollHeight + '\u001f' + el.clientHeight);
        }, { passive: true });
        return;
      case 'animation':
        if (!el || !a) return;
        el.classList.remove(a);
        void el.offsetWidth;
        el.classList.add(a);
        return;
      case 'classAdd':    if (el) el.classList.add(a); return;
      case 'classRemove': if (el) el.classList.remove(a); return;
      case 'timeout':     setTimeout(function () { post('fs_ui_timeout', [parseInt(a, 10)]); }, parseInt(b, 10) || 0); return;
      // Sign = which way the panel grows relative to the pointer delta, and it
      // is fixed by WHICH EDGE the divider is on - the same geometry the wasm
      // adapter uses:
      //   split    (right side panel, divider = its LEFT edge): drag left = wider
      //   vsplit   (bottom panel, divider = its TOP edge):       drag up   = taller
      //   navsplit (nav rail, divider = its RIGHT edge):         drag right = wider
      // These were all negated here, so every divider grew the WRONG way in the
      // native window ("拖动方向和实际方向相反").
      case 'split':    splitter(i, j, 'fs_ui_split', parseInt(a, 10), 0, -1); return;
      case 'vsplit':   splitter(i, j, 'fs_ui_vsplit', parseInt(a, 10), 1, -1); return;
      case 'navsplit': splitter(i, j, 'fs_ui_nav_split', parseInt(a, 10), 0, 1); return;
      case 'outside':
        if (!el) return;
        el.__fsOutCb = parseInt(a, 10);
        // Register in the ONE dismissal map instead of installing a document
        // listener per popup (see the dispatcher near the top).
        S.outside[i] = el;
        return;
      case 'placePopup': {
        if (!el || !el2) return;
        var ar = el2.getBoundingClientRect();
        var vw = window.innerWidth, vh = window.innerHeight;
        var gap = 8;
        var ph = el.offsetHeight || 420, pw = el.offsetWidth || 640;
        var cb = el.offsetParent || document.body;
        var cr = cb.getBoundingClientRect();
        var ax = ar.left - cr.left - cb.clientLeft;
        var ay = ar.top - cr.top - cb.clientTop;
        var below = vh - ar.bottom - gap;
        var above = ar.top - gap;
        el.style.bottom = 'auto'; el.style.top = 'auto';
        if (below >= ph || below >= above) {
          el.style.top = Math.round(ay + ar.height + gap) + 'px';
          el.classList.add('below');
          // Never extend over the anchor (or the control above it): a popup
          // taller than the free space must scroll, not swallow clicks meant
          // for the input.
          el.style.maxHeight = Math.max(120, vh - ar.bottom - gap - 8) + 'px';
        } else {
          el.style.top = Math.round(ay - ph - gap) + 'px';
          el.classList.remove('below');
          el.style.maxHeight = Math.max(120, ar.top - gap - 8) + 'px';
        }
        var leftVp = ar.left;
        if (leftVp + pw > vw - 8) leftVp = vw - pw - 8;
        if (leftVp < 8) leftVp = 8;
        el.style.left = Math.round(leftVp - cr.left - cb.clientLeft) + 'px';
        el.style.right = 'auto';
        return;
      }
      case 'tabDrag':
        if (!el) return;
        el.__fsTabCb = parseInt(a, 10);
        if (el.__fsTabInit) return;
        el.__fsTabInit = 1;
        (function () {
          var fromEl = null, ghost = null, lastTarget = null, dropAfter = 0;
          function isTab(t) {
            return t && t.classList &&
                   (t.classList.contains('tab') || t.classList.contains('ptab'));
          }
          el.addEventListener('mousedown', function (ev) {
            if (ev.button !== 0) return;
            // The press usually lands on the tab's TEXT span, not the tab div.
            // The old `isTab(ev.target)` check rejected that and drag never
            // started ("鼠标放文字上甚至都拖不了"). Climb to the tab like the
            // wasm adapter does.
            var t = ev.target;
            while (t && t !== el && !isTab(t)) t = t.parentElement;
            if (!t || t === el || !isTab(t)) return;
            if (t.classList.contains('add')) return;
            if (ev.target.closest && ev.target.closest('.tab-close')) return;
            // No text selection while dragging (see the wasm adapter).
            ev.preventDefault();
            fromEl = t;
          });
          el.addEventListener('mousemove', function (ev) {
            if (!fromEl) return;
            var dx = ev.clientX - fromEl.getBoundingClientRect().left;
            if (!ghost && Math.abs(dx) < 6) return;
            if (!ghost) {
              ghost = fromEl.cloneNode(true);
              ghost.classList.add('tab-ghost');
              fromEl.classList.add('dragging');
              document.body.appendChild(ghost);
            }
            ghost.style.position = 'fixed';
            ghost.style.left = ev.clientX + 8 + 'px';
            ghost.style.top = ev.clientY + 8 + 'px';
            ghost.style.pointerEvents = 'none';
            var t = document.elementFromPoint(ev.clientX, ev.clientY);
            while (t && !isTab(t)) t = t.parentElement;
            if (t && t.classList.contains('add')) t = null;
            if (t !== lastTarget) {
              if (lastTarget) lastTarget.classList.remove('drop-target');
              if (t) t.classList.add('drop-target');
              lastTarget = t;
            }
            if (lastTarget) {
              var tr = lastTarget.getBoundingClientRect();
              dropAfter = ev.clientX > tr.left + tr.width / 2 ? 1 : 0;
            }
          });
          function finish() {
            if (ghost) { ghost.remove(); ghost = null; }
            if (lastTarget) { lastTarget.classList.remove('drop-target'); }
            if (fromEl && lastTarget && lastTarget !== fromEl &&
                el.__fsTabCb) {
              var f = fromEl.getAttribute('data-key');
              var t = lastTarget.getAttribute('data-key');
              if (f && t) {
                post('fs_ui_tab_drag', [el.__fsTabCb, f + '\t' + t + '\t' + dropAfter]);
              }
            }
            if (fromEl) fromEl.classList.remove('dragging');
            fromEl = null; lastTarget = null; dropAfter = 0;
          }
          el.addEventListener('mouseup', finish);
          document.addEventListener('mouseup', finish);
        })();
        return;
      case 'keyInput':
        if (!el) return;
        el.__fsKeyCb = parseInt(a, 10);
        if (el.__fsKeyInit) return;
        el.__fsKeyInit = 1;
        if (!el.hasAttribute('tabindex')) el.setAttribute('tabindex', '0');
        el.style.outline = 'none';
        function send(kind, key, text, ev) {
          post('fs_ui_key_input', [el.__fsKeyCb, JSON.stringify({
            key: key || '', text: text || '',
            ctrl: !!(ev && ev.ctrlKey), alt: !!(ev && ev.altKey),
            shift: !!(ev && ev.shiftKey), meta: !!(ev && ev.metaKey),
            paste: kind === 'paste'
          })]);
        }
        el.addEventListener('keydown', function (ev) {
          ev.preventDefault(); ev.stopPropagation();
          send('keydown', ev.key, (ev.key && ev.key.length > 1) ? '' : ev.key, ev);
        });
        el.addEventListener('keypress', function (ev) { ev.preventDefault(); ev.stopPropagation(); });
        el.addEventListener('paste', function (ev) {
          ev.preventDefault(); ev.stopPropagation();
          var text = '';
          try { text = (ev.clipboardData || window.clipboardData).getData('text') || ''; } catch (e) {}
          if (text) send('paste', '', text, ev);
        });
        el.addEventListener('mousedown', function () { try { el.focus(); } catch (e) {} });
        return;
      case 'cellSize':
        if (!el) return;
        el.__fsCellCb = parseInt(a, 10);
        if (!el.__fsCellInit) {
          el.__fsCellInit = 1;
          function report() {
            var probe = el.__fsProbe;
            if (!probe) {
              probe = document.createElement('span');
              probe.textContent = 'MMMMMMMMMM';
              probe.style.position = 'absolute';
              probe.style.visibility = 'hidden';
              probe.style.whiteSpace = 'pre';
              probe.style.pointerEvents = 'none';
              var cs = getComputedStyle(el);
              probe.style.font = cs.font;
              probe.style.fontFamily = cs.fontFamily;
              probe.style.fontSize = cs.fontSize;
              probe.style.lineHeight = cs.lineHeight;
              probe.style.letterSpacing = cs.letterSpacing;
              el.appendChild(probe);
              el.__fsProbe = probe;
            }
            var w = probe.getBoundingClientRect().width / 10;
            var lh = probe.getBoundingClientRect().height;
            if (!(w > 0) || !(lh > 0)) return;
            var cs2 = getComputedStyle(el);
            var pad = parseFloat(cs2.paddingLeft) + parseFloat(cs2.paddingRight);
            var box = el.getBoundingClientRect();
            var cols = Math.floor((box.width - pad) / w);
            var rows = Math.floor(box.height / lh);
            if (cols < 20) cols = 20;
            if (rows < 5) rows = 5;
            post('fs_ui_cell_size', [el.__fsCellCb, cols, rows]);
          }
          if (typeof ResizeObserver !== 'undefined') {
            el.__fsCellRO = new ResizeObserver(report);
            el.__fsCellRO.observe(el);
          }
          window.addEventListener('resize', report);
          requestAnimationFrame(report);
        }
        return;
      case 'filePicker':
        if (!el) return;
        el.__fsPickCb = parseInt(a, 10);
        el.__fsPickPid = b;
        if (el.__fsPickInit) return;
        el.__fsPickInit = 1;
        el.addEventListener('click', function (ev) {
          ev.preventDefault(); ev.stopPropagation();
          var inp = document.createElement('input');
          inp.type = 'file';
          inp.multiple = true;
          inp.style.display = 'none';
          document.body.appendChild(inp);
          inp.addEventListener('change', function () {
            var files = Array.prototype.slice.call(inp.files || []);
            document.body.removeChild(inp);
            // No server here: hand the names to C++, which copies the bytes
            // itself through the backend (the desktop build has real paths).
            var names = files.map(function (f) { return f.name; });
            post('fs_ui_file_pick', [el.__fsPickCb, JSON.stringify({ names: names })]);
          });
          inp.click();
        });
        return;
      case 'dropZone':
        if (!el) return;
        el.__fsDropCb = parseInt(a, 10);
        if (el.__fsDropInit) return;
        el.__fsDropInit = 1;
        el.addEventListener('dragover', function (ev) {
          ev.preventDefault();
          try { ev.dataTransfer.dropEffect = 'copy'; } catch (e) {}
          el.classList.add('drop-hover');
        });
        el.addEventListener('dragleave', function (ev) {
          if (ev.relatedTarget && el.contains(ev.relatedTarget)) return;
          el.classList.remove('drop-hover');
        });
        el.addEventListener('drop', function (ev) {
          ev.preventDefault();
          el.classList.remove('drop-hover');
          var kind = 'text', value = '';
          try {
            var dt = ev.dataTransfer;
            var items = dt.items;
            if (items && items.length && items[0].webkitGetAsEntry) {
              var entry = items[0].webkitGetAsEntry();
              if (entry) { kind = entry.isDirectory ? 'dir' : 'file'; value = entry.name; }
            }
            if (!value && dt.files && dt.files.length) { kind = 'file'; value = dt.files[0].name; }
            if (!value && dt.getData) {
              var uri = dt.getData('text/uri-list');
              if (uri) {
                var nl = uri.indexOf('\n');
                var first = (nl >= 0 ? uri.substring(0, nl) : uri).replace('\r', '');
                if (first && first.charAt(0) !== '#') { kind = 'url'; value = first; }
              }
            }
            if (!value && dt.getData) { value = dt.getData('text/plain') || ''; kind = 'text'; }
          } catch (e) {}
          if (!value) return;
          post('fs_ui_drop', [el.__fsDropCb, kind, value]);
        });
        return;
      case 'globalKey':
        if (globalThis.__fsGlobalKey) return;
        globalThis.__fsGlobalKey = 1;
        document.addEventListener('keydown', function (ev) {
          // Modifiers are part of the key: "Ctrl+W" is a different command from
          // "w", and the shortcut table defines its bindings with them.
          var k = ev.key || '';
          var mods = '';
          if (ev.ctrlKey) mods += 'Ctrl+';
          if (ev.metaKey) mods += 'Meta+';
          if (ev.altKey) mods += 'Alt+';
          if (ev.shiftKey) mods += 'Shift+';
          post('fs_ui_key', [mods + k]);
        });
        return;
      case 'copySelection':
        // Copy the selection WITH formatting. navigator.clipboard.write with a
        // ClipboardItem is the only API that puts text/html on the clipboard;
        // the plain-text path is the fallback when the engine refuses.
        (function () {
          var sel = window.getSelection ? window.getSelection() : null;
          if (!sel || sel.isCollapsed || sel.rangeCount === 0) return;
          var box = document.createElement('div');
          box.appendChild(sel.getRangeAt(0).cloneContents());
          var html = box.innerHTML;
          var plain = sel.toString();
          if (navigator.clipboard && navigator.clipboard.write &&
              typeof ClipboardItem === 'function') {
            try {
              var item = new ClipboardItem({
                'text/html': new Blob([html], { type: 'text/html' }),
                'text/plain': new Blob([plain], { type: 'text/plain' })
              });
              navigator.clipboard.write([item]).catch(function () {
                if (plain && navigator.clipboard.writeText) {
                  navigator.clipboard.writeText(plain).catch(function () {});
                }
              });
              return;
            } catch (e) {}
          }
          if (plain) post('fs_ui_copy_plain', [plain]);
        })();
        return;
      case 'copy':
      case 'execEdit':
        // Runs a browser edit command against the field the menu was opened on.
        // The app draws its own menu over text fields, so cut/copy/paste/
        // select-all come from here rather than from the (suppressed) native
        // menu. Focus first: clicking the menu item took it away.
        (function () {
          var el = editTarget();
          if (el && el.focus) { try { el.focus(); } catch (e) {} }
          try { document.execCommand(a, false, null); } catch (e) {}
        })();
        return;
      case 'setCaret':
        // The app replaced a control's value (inline path completion); put the
        // caret after the inserted text instead of leaving it at the end.
        (function () {
          var el = N(i);
          if (!el) return;
          if (el.focus) { try { el.focus(); } catch (e) {} }
          try {
            var pos = parseInt(j, 10);
            if (!(pos >= 0)) pos = 0;
            var n = (el.value == null) ? 0 : el.value.length;
            if (pos > n) pos = n;
            if (typeof el.setSelectionRange === 'function') el.setSelectionRange(pos, pos);
          } catch (err) {}
        })();
        return;
      case 'insertText':
        // Insert text obtained from the NATIVE clipboard. No clipboard API and
        // no permission: the WebView2 host read the text itself.
        (function () {
          var el = editTarget();
          if (!el) return;
          if (el.focus) { try { el.focus(); } catch (e) {} }
          try {
            var s = el.selectionStart, e2 = el.selectionEnd;
            if (typeof s === 'number' && typeof e2 === 'number') {
              el.value = el.value.slice(0, s) + a + el.value.slice(e2);
              el.selectionStart = el.selectionEnd = s + a.length;
            } else {
              el.value += a;
            }
            el.dispatchEvent(new Event('input', { bubbles: true }));
          } catch (err) {}
        })();
        return;
      case 'pasteClip':
        // execCommand('paste') is refused by every modern engine; the async
        // clipboard API is the only way, and it needs a user gesture (the menu
        // click IS one). Insert at the caret and fire `input` so the app's
        // handler sees the new value.
        (function () {
          var el = editTarget();
          if (!el || !navigator.clipboard || !navigator.clipboard.readText) return;
          if (el.focus) { try { el.focus(); } catch (e) {} }
          navigator.clipboard.readText().then(function (t) {
            if (!t) return;
            try {
              var s = el.selectionStart, e2 = el.selectionEnd;
              if (typeof s === 'number' && typeof e2 === 'number') {
                el.value = el.value.slice(0, s) + t + el.value.slice(e2);
                el.selectionStart = el.selectionEnd = s + t.length;
              } else {
                el.value += t;
              }
              el.dispatchEvent(new Event('input', { bubbles: true }));
            } catch (err) {}
          }).catch(function () {});
        })();
        return;
      case 'userCss': {
        var st = document.getElementById('fs-user-css');
        if (!st) {
          st = document.createElement('style');
          st.id = 'fs-user-css';
          document.head.appendChild(st);
        }
        st.textContent = a;
        return;
      }
      case 'appearance': {
        var root = document.documentElement;
        var parts = b.split('\u001f');
        var pal = a, mode = parts[0] || 'auto', font = parts[1] || '';
        var mono = parts[2] || '', size = parseInt(parts[3], 10) || 0;
        var tabs = parts[4] || 'top', hl = parts[5] || '1';
        var style = parts[6] || 'classic';
        var accent = parts[7] || '';
        if (mode === 'auto' || !mode) {
          mode = (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches)
                 ? 'dark' : 'light';
        }
        var cls = [];
        for (var ci = 0; ci < root.classList.length; ci++) {
          var c = root.classList[ci];
          if (c.indexOf('palette-') !== 0) cls.push(c);
        }
        if (pal) cls.push('palette-' + pal);
        root.className = cls.join(' ');
        root.setAttribute('data-mode', mode);
        root.setAttribute('data-style', style);
        root.setAttribute('data-tabs', tabs);
        root.setAttribute('data-code-highlight', hl === '1' ? '1' : '0');
        // A custom accent from the colour wheel wins over the palette class.
        root.style.setProperty('--accent', accent || '');
        root.style.setProperty('--font-user', font ? ('"' + font + '", var(--font-base)') : '');
        root.style.setProperty('--mono-user', mono ? ('"' + mono + '", var(--mono-base)') : '');
        root.style.setProperty('--font-size-user', size > 0 ? (size + 'px') : '');
        return;
      }
      default: return;
    }
  };
})();
// Tell C++ the document exists before it mounts the UI. On a slow engine the
// old code built into the pre-navigation document and the real page replaced
// it, leaving a blank window. Node 1 is (re)bound to this document's #fs-root
// here as well: the host's root registration ran before the navigation.
(function () {
  function ready() {
    var S = globalThis.__fsDom;
    var r = null;
    if (S) {
      r = document.getElementById('fs-root');
      if (r) { S.nodes[1] = r; r.__fsId = 1; }
    }
    try {
      if (typeof fs_ui_ready === 'function')
        fs_ui_ready(document.URL + ' root=' + (r ? 1 : 0));
    } catch (e) {}
  }
  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', ready);
  } else {
    ready();
  }
})();
// Resize edges. The custom window covers the frame (WM_NCCALCSIZE on Windows,
// gtk_window_set_decorated(FALSE) on GTK), so the native non-client edge is not
// hit-testable. These 5px edge bands use the same "begin a resize" path as a
// real frame; no blank border is reserved in the layout.
// Only installed where the HOST says the window is frameless (Win32/GTK4): on
// macOS the native frame still owns resizing, and an active band would swallow
// presses in the 5px inside the client edge.
(function () {
  if (!window.__fsEdgeResize) return;
  var edge = 0;
  var names = {
    10: 'w', 11: 'e', 12: 'n', 13: 'nw', 14: 'ne', 15: 's', 16: 'sw', 17: 'se'
  };
  var cursorFor = {
    10: 'w-resize', 11: 'e-resize', 12: 'n-resize', 13: 'nw-resize',
    14: 'ne-resize', 15: 's-resize', 16: 'sw-resize', 17: 'se-resize'
  };
  var styled = false;
  // !important on DESCENDANTS: a child with its own cursor (tabs use
  // cursor:default, buttons use pointer) would otherwise keep it inside the
  // band, so the resize affordance would be invisible over the top strip.
  function ensureStyle() {
    if (styled || !document.documentElement) return;
    styled = true;
    var css = '';
    for (var k in names) {
      css += 'html[data-fs-edge="' + names[k] + '"],html[data-fs-edge="' +
             names[k] + '"] *{cursor:' + cursorFor[k] + '!important}';
    }
    var st = document.createElement('style');
    st.textContent = css;
    (document.head || document.documentElement).appendChild(st);
  }
  function paint(e) {
    if (e === edge) return;
    edge = e;
    ensureStyle();
    if (!document.documentElement) return;
    if (e) document.documentElement.setAttribute('data-fs-edge', names[e]);
    else document.documentElement.removeAttribute('data-fs-edge');
  }
  // The host owns the maximized state (the page cannot see a native frame). A
  // maximized window has no draggable border, so the band has to be dropped at
  // once instead of waiting for the next mousemove to notice.
  window.__fsSetEdgeMaximized = function (on) {
    window.__fsMaximized = on ? 1 : 0;
    if (on) paint(0);
  };
  function pick(ev) {
    // A maximized window has no draggable border: the edge bands are CSS inside
    // the page, so without this check hovering the outer 5px still showed a
    // resize cursor and started a resize the window cannot honour.
    if (window.__fsMaximized) return 0;
    var x = ev.clientX, y = ev.clientY;
    var w = window.innerWidth, h = window.innerHeight, b = 5;
    var left = x < b, right = x >= w - b, top = y < b, bottom = y >= h - b;
    if (top && left) return 13;
    if (top && right) return 14;
    if (bottom && left) return 16;
    if (bottom && right) return 17;
    if (left) return 10;
    if (right) return 11;
    if (top) return 12;
    if (bottom) return 15;
    return 0;
  }
  document.addEventListener('mousemove', function (ev) {
    // The titlebar setting can be toggled live; never claim the edge while the
    // native frame is back.
    paint(window.__fsFrameless === 0 ? 0 : pick(ev));
  }, true);
  document.addEventListener('mousedown', function (ev) {
    if (window.__fsFrameless === 0) return;
    var e = pick(ev);
    if (!e) return;
    ev.preventDefault();
    ev.stopPropagation();
    paint(0);
    try { if (typeof fs_ui_resize === 'function') fs_ui_resize(e); }
    catch (err) {}
  }, true);
  document.addEventListener('mouseup', function () { paint(0); }, true);
  window.addEventListener('blur', function () { paint(0); });
})();
)JS";

// The glue above uses `post(name, args)` to call back into C++. webview exposes
// bindings as async functions, so `post` is fire-and-forget: it hands the
// payload to the named binding and ignores the returned promise.
const char* kPostJs = R"JS(
(function () {
  if (globalThis.__fsPostReady) return;
  globalThis.__fsPostReady = 1;
})();
)JS";

// Opt-in flag for the border resize bands. Injected only on platforms whose
// frameless window has no native resize edge (Win32 / GTK4), so the same glue
// can serve macOS without swallowing presses inside its native frame.
const char* kResizeInitJs = "window.__fsEdgeResize = 1;";

// ---------------------------------------------------------------------------
// Frameless window / custom title bar.
//
// The app draws its own title bar (web UI) when `ui.removeTitlebar` is on. This
// block removes the system decoration and provides the two things a frameless
// window still needs:
//
//   * dragging  - Windows: WM_NCHITTEST returning HTCAPTION for the title strip,
//                 so the OS moves the window and double-click maximizes it.
//                 GTK (X11 and Wayland): a drag gesture over the title strip
//                 calls gdk_toplevel_begin_move(); X11 gets _NET_WM_MOVERESIZE,
//                 Wayland the xdg_toplevel.move hint the compositor wants.
//   * buttons   - the web UI's buttons call window_action() (minimize /
//                 maximize-restore / close) below.
//
// The strip geometry is kTitleBarHeight / kTitleBarButtonsWidth from ui_dom.hpp;
// web/style.css keeps `.titlebar` in sync. The rightmost buttons are EXCLUDED
// from the drag hit test so their clicks reach the page.
// ---------------------------------------------------------------------------
bool g_frameless_active = false;  // one native window per process
// Drag rectangle reported by the UI (CSS px). 0 height = nothing draggable yet.
int g_drag_x = 0;
int g_drag_y = 0;
int g_drag_w = 0;
int g_drag_h = 0;

#if defined(_WIN32)

// Keep the NORMAL overlapped-window styles (WS_CAPTION etc.) even when the
// frame is hidden. Style bits are what make Windows treat the window as a
// regular top-level window: a WS_POPUP window is treated as fullscreen when
// maximized, so Windows hides the taskbar and skips the DWM minimize/maximize
// animation. Visual framelessness comes from WM_NCCALCSIZE below (and, when
// decorated, from the untouched default processing), never from WS_POPUP.
WNDPROC g_old_wndproc = nullptr;
// Native caption double-click. The page's mousedown must NOT start a caption
// move immediately: that enters a modal move loop and swallows the second
// click. Instead the press takes CAPTURE (so the top-level sees the mouse
// moves over the WebView child), and only a real movement hands the drag to
// the OS. A press/release without movement stays an ordinary click.
ULONGLONG g_last_title_down = 0;
ULONGLONG g_suppress_toggle_until = 0;
bool g_title_press = false;
bool g_title_capture = false;
bool g_title_dblclick = false;
POINT g_title_start = {0, 0};
// 标题栏按下会把鼠标捕获抢到 native 窗口，键盘焦点也跟着离开 WebView 子窗口，
// 于是输入框失焦（用户报的“标题栏可能被 focus 然后使输入框失去焦点”）。
// 这里记住“按下前 WebView 里有没有焦点”，松手/取消时把焦点还回去。
bool g_title_restore_focus = false;

LRESULT CALLBACK frameless_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_MOUSEMOVE && g_title_press) {
    POINT p;
    ::GetCursorPos(&p);
    const int dx = p.x - g_title_start.x;
    const int dy = p.y - g_title_start.y;
    if (dx >= ::GetSystemMetrics(SM_CXDRAG) ||
        dx <= -::GetSystemMetrics(SM_CXDRAG) ||
        dy >= ::GetSystemMetrics(SM_CYDRAG) ||
        dy <= -::GetSystemMetrics(SM_CYDRAG)) {
      g_title_press = false;
      g_title_capture = false;
      g_title_dblclick = false;
      // Starting a drag must not arm the next press as a double-click.
      g_last_title_down = 0;
      if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
        std::fprintf(stderr, "[webview] title drag starts at %d,%d\n", p.x, p.y);
        std::fflush(stderr);
      }
      ::ReleaseCapture();
      // The system move loop takes over from here.
      ::SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION,
                     MAKELPARAM(p.x, p.y));
    }
    return 0;
  }
  if (msg == WM_LBUTTONUP && g_title_press) {
    // A click. If it was the SECOND click of a double-click, maximize on the
    // RELEASE: when the button is still down Windows ignores SC_MAXIMIZE while
    // the WebView child holds mouse capture (this was why the native path did
    // nothing even though the double-click was detected).
    const bool dbl = g_title_dblclick;
    g_title_press = false;
    g_title_capture = false;
    g_title_dblclick = false;
    ::ReleaseCapture();
    // 把键盘焦点还给 WebView（见 g_title_restore_focus 的说明）。
    if (g_title_restore_focus) {
      g_title_restore_focus = false;
      if (HWND child = ::GetWindow(hwnd, GW_CHILD)) {
        ::SetFocus(child);
      }
    }
    if (dbl) {
      g_suppress_toggle_until = ::GetTickCount64() + 400;
      // The exact message a native caption double-click delivers. DefWindowProc
      // performs the maximize/restore (including DWM animation); this keeps the
      // behavior aligned with the OS instead of duplicating the toggle.
      POINT p;
      ::GetCursorPos(&p);
      ::SendMessageW(hwnd, WM_NCLBUTTONDBLCLK, HTCAPTION,
                     MAKELPARAM(p.x, p.y));
      if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
        std::fprintf(stderr, "[webview] after double-click zoomed=%d\n",
                     ::IsZoomed(hwnd) ? 1 : 0);
        std::fflush(stderr);
      }
    } else if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
      std::fprintf(stderr, "[webview] title click (no drag)\n");
      std::fflush(stderr);
    }
    return 0;
  }
  if (msg == WM_CAPTURECHANGED && g_title_press) {
    g_title_press = false;
    g_title_capture = false;
    g_title_dblclick = false;
  }
  if (msg == WM_NCCALCSIZE && wp) {
    // Client = whole window for a floating window (removes the blank resize
    // band). MAXIMIZED: the native window rect is already right (the frame is
    // offscreen on the sides and the taskbar stays visible because the window
    // keeps its overlapped styles), but the frame is still part of the client
    // rect; expose exactly the work area so the UI is not pushed 24px down by
    // the caption. This only shapes the client, it does not replace the native
    // maximize behavior.
    if (::IsZoomed(hwnd)) {
      NCCALCSIZE_PARAMS* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
      MONITORINFO mi;
      mi.cbSize = sizeof(mi);
      if (::GetMonitorInfoW(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                            &mi)) {
        p->rgrc[0] = mi.rcWork;
      }
    }
    return 0;
  }
  if (g_old_wndproc) {
    return ::CallWindowProcW(g_old_wndproc, hwnd, msg, wp, lp);
  }
  return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void apply_frameless(webview_t w, bool on) {
  HWND hwnd = static_cast<HWND>(webview_get_window(w));
  if (!hwnd) return;
  // Native DWM rounded corners (Windows 11). A window whose non-client area is
  // removed by WM_NCCALCSIZE otherwise falls back to a square client edge.
  // The attribute does not exist on Windows 10; the call simply fails there.
  {
    typedef HRESULT(WINAPI * DwmSetWindowAttributeFn)(HWND, DWORD, LPCVOID,
                                                      DWORD);
    static HMODULE dwm = ::LoadLibraryW(L"dwmapi.dll");
    static DwmSetWindowAttributeFn set_attr =
        dwm ? reinterpret_cast<DwmSetWindowAttributeFn>(
                  ::GetProcAddress(dwm, "DwmSetWindowAttribute"))
            : nullptr;
    if (set_attr) {
      const DWORD kCornerPreference = 33;  // DWMWA_WINDOW_CORNER_PREFERENCE
      const int pref = on ? 2 : 0;         // ROUND / DEFAULT
      set_attr(hwnd, kCornerPreference, &pref, sizeof(pref));
    }
  }
  const bool was_maximized = ::IsZoomed(hwnd) != 0;
  if (was_maximized) ::ShowWindow(hwnd, SW_RESTORE);
  LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
  // Same style in both states: see the note above g_old_wndproc. Only the
  // WM_NCCALCSIZE subclass is installed/removed.
  style |= WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX |
           WS_MAXIMIZEBOX;
  style &= ~WS_POPUP;
  if (on) {
    if (!g_old_wndproc) {
      g_old_wndproc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
          hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(frameless_wndproc)));
    }
  } else {
    if (g_old_wndproc) {
      ::SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(g_old_wndproc));
      g_old_wndproc = nullptr;
    }
  }
  ::SetWindowLongPtrW(hwnd, GWL_STYLE, style);
  ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_FRAMECHANGED);
  if (was_maximized) ::ShowWindow(hwnd, SW_MAXIMIZE);
}

bool is_maximized(webview_t w) {
  HWND hwnd = static_cast<HWND>(webview_get_window(w));
  return hwnd && ::IsZoomed(hwnd) != 0;
}

void do_window_action(webview_t w, WindowAction a) {
  if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
    std::fprintf(stderr, "[webview] window_action=%d\n", static_cast<int>(a));
  }
  HWND hwnd = static_cast<HWND>(webview_get_window(w));
  if (!hwnd) return;
  // WM_SYSCOMMAND, not ShowWindow: Windows runs its DWM minimize/maximize
  // animation (and honors the user's animation setting) for the system command.
  switch (a) {
    case WindowAction::kMinimize:
      ::PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
      break;
    case WindowAction::kToggleMaximize:
      // A native double-click already toggled; the browser's dblclick event
      // arrives just after and must not undo it.
      if (::GetTickCount64() < g_suppress_toggle_until) break;
      ::PostMessageW(hwnd, WM_SYSCOMMAND,
                     ::IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
      break;
    case WindowAction::kClose: ::PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
  }
}

// WebView2 renders into a CHILD window that returns HTCLIENT from WM_NCHITTEST,
// so a top-level WM_NCHITTEST never sees the title strip (WebView2Feedback
// #446). The page therefore hit-tests its own drag area and reports the press.
//
// Do NOT start the caption move on the press itself: that enters a modal move
// loop and swallows the second click. The press takes capture, a real movement
// hands the drag to the OS, and a press/release without movement stays an
// ordinary click. A second press is maximized on its RELEASE (SC_MAXIMIZE is
// ignored while the WebView child still holds capture).
void begin_move(webview_t w) {
  HWND hwnd = static_cast<HWND>(webview_get_window(w));
  if (!hwnd) return;
  const ULONGLONG now = ::GetTickCount64();
  if (g_title_press) {
    g_title_press = false;
    g_title_capture = false;
    g_title_dblclick = false;
    ::ReleaseCapture();
  }
  if (g_last_title_down != 0 &&
      now - g_last_title_down <= ::GetDoubleClickTime()) {
    if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
      std::fprintf(stderr, "[webview] double click (delta=%llu)\n",
                   static_cast<unsigned long long>(now - g_last_title_down));
      std::fflush(stderr);
    }
    g_last_title_down = 0;
    const bool down = (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    if (down) {
      // Maximize on the RELEASE (see WM_LBUTTONUP): while the button is down
      // and the WebView child holds capture, SC_MAXIMIZE is ignored.
      g_title_dblclick = true;
      g_title_press = true;
      ::GetCursorPos(&g_title_start);
      ::SetCapture(hwnd);
      g_title_capture = (::GetCapture() == hwnd);
    }
    if (!g_title_capture) {
      // Fast click already released (or capture refused): the button is up, so
      // the system command applies immediately.
      g_title_press = false;
      g_title_dblclick = false;
      g_suppress_toggle_until = now + 400;
      ::SendMessageW(hwnd, WM_SYSCOMMAND,
                     ::IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
    }
    return;
  }
  g_last_title_down = now;
  // The binding call is asynchronous (WebView2 IPC); a very fast click may
  // already be released here. Treat it as a click, not a drag.
  const bool down = (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
  if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
    std::fprintf(stderr, "[webview] begin_move button=%d now=%llu last=%llu\n",
                 down ? 1 : 0, static_cast<unsigned long long>(now),
                 static_cast<unsigned long long>(g_last_title_down));
    std::fflush(stderr);
  }
  if (!down) return;
  ::GetCursorPos(&g_title_start);
  g_title_press = true;
  // 记住“按下前焦点在 WebView 里”。SetCapture 会把键盘焦点拉到 native 窗口，
  // 输入框因此失焦（用户报的“标题栏被 focus 后输入框失去焦点”）。
  {
    HWND child = ::GetWindow(hwnd, GW_CHILD);
    g_title_restore_focus = child && (::GetFocus() == child);
  }
  // Capture lets this window see the first real move even though the pointer
  // is over the WebView2 child. Without it the move never reached us and the
  // window could not be dragged.
  ::SetCapture(hwnd);
  g_title_capture = (::GetCapture() == hwnd);
  if (!g_title_capture) {
    // Capture refusal is rare; fall back to the old immediate move so drag
    // still works (double-click is then handled by the page's dblclick).
    g_title_press = false;
    ::SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
  }
}

// Edge overlays in the page report HTLEFT/HTTOP/...; WS_THICKFRAME is still
// present, so this is a normal Windows resize with no reserved blank border.
void begin_resize(webview_t w, int edge) {
  if (edge < HTLEFT || edge > HTBOTTOMRIGHT) return;
  if (!g_frameless_active) return;
  // Second line of defence: the page-side band already refuses while maximized,
  // but a stale document (or the native caption menu) can still ask, and
  // WM_NCLBUTTONDOWN on a maximized window would leave it in a bogus size.
  if (is_maximized(w)) return;
  HWND hwnd = static_cast<HWND>(webview_get_window(w));
  if (!hwnd) return;
  ::ReleaseCapture();
  ::SendMessageW(hwnd, WM_NCLBUTTONDOWN, static_cast<WPARAM>(edge), 0);
}

#elif defined(__APPLE__)

// macOS keeps its own title bar (the request explicitly excludes it).
void apply_frameless(webview_t, bool) {}
bool is_maximized(webview_t) { return false; }
void do_window_action(webview_t, WindowAction) {}
void begin_move(webview_t) {}
void begin_resize(webview_t, int) {}

#else  // GTK 4: X11 and Wayland

GtkGesture* g_title_drag = nullptr;

// Drag on the custom title strip. The threshold makes this fire only on a real
// drag, so a click/double-click in the strip still reaches the web page (which
// toggles maximize on dblclick). gdk_toplevel_begin_move is the platform hint:
// _NET_WM_MOVERESIZE on X11, xdg_toplevel.move on Wayland.
void on_title_drag_begin(GtkGestureDrag* g, double sx, double sy, gpointer) {
  if (!g_frameless_active) return;
  // Only the rectangle the UI marked as draggable. In top-tab mode that is the
  // left handle; the rest of the band holds real tab buttons.
  if (g_drag_h <= 0) return;
  if (sy < g_drag_y || sy >= g_drag_y + g_drag_h) return;
  // x is a START, not only meaningful when a width is given: the settings chrome
  // reports x = kWindowButtonWidth, w = -1 ("to the buttons"), and the back
  // arrow at x < start must not start a window drag.
  if (sx < g_drag_x) return;
  if (g_drag_w > 0 && sx >= g_drag_x + g_drag_w) return;
  GtkWidget* widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
  if (!widget) return;
  // The rightmost window buttons are never a drag target, even for a
  // full-width region (left-tab mode).
  if (sx > gtk_widget_get_width(widget) - kTitleBarButtonsWidth) return;
  GtkNative* native = gtk_widget_get_native(widget);
  if (!native) return;
  GdkSurface* surface = gtk_native_get_surface(native);
  if (!surface || !GDK_IS_TOPLEVEL(surface)) return;
  GdkDevice* device = gtk_gesture_get_device(GTK_GESTURE(g));
  if (!device) return;
  // Use the gesture's event time when there is one: X11's _NET_WM_MOVERESIZE
  // wants a real timestamp, and 0 (GDK_CURRENT_TIME) is rejected by some WMs.
  guint32 ts = GDK_CURRENT_TIME;
  GdkEvent* ev = gtk_gesture_get_last_event(
      GTK_GESTURE(g),
      gtk_gesture_single_get_current_sequence(GTK_GESTURE_SINGLE(g)));
  if (ev) ts = gdk_event_get_time(ev);
  gdk_toplevel_begin_move(GDK_TOPLEVEL(surface), device, 1, sx, sy, ts);
  gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}

void install_frameless_hit_test(webview_t w) {
  if (g_title_drag) return;
  GtkWidget* view = static_cast<GtkWidget*>(
      webview_get_native_handle(w, WEBVIEW_NATIVE_HANDLE_KIND_UI_WIDGET));
  if (!view) return;
  GtkGesture* g = gtk_gesture_drag_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(g), 1);
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(g),
                                             GTK_PHASE_CAPTURE);
  g_signal_connect(g, "drag-begin", G_CALLBACK(on_title_drag_begin), nullptr);
  gtk_widget_add_controller(view, GTK_EVENT_CONTROLLER(g));
  g_title_drag = g;
}

void apply_frameless(webview_t w, bool on) {
  GtkWindow* win = static_cast<GtkWindow*>(webview_get_window(w));
  if (!win) return;
  gtk_window_set_decorated(win, on ? FALSE : TRUE);
  // Install the drag gesture even when the system bar is on: the setting can be
  // toggled live and the callback checks g_frameless_active.
  install_frameless_hit_test(w);
}

bool is_maximized(webview_t w) {
  GtkWindow* win = static_cast<GtkWindow*>(webview_get_window(w));
  return win && gtk_window_is_maximized(win);
}

// Floating size recorded just before maximizing. On Wayland, unmaximizing
// without an explicit restore size can leave the toplevel at the maximized size
// (the compositor never saw a floating geometry from the client); X11 WMs keep
// their own restore size, so this is only applied on Wayland.
int g_restore_w = 0;
int g_restore_h = 0;

void restore_floating_size(GtkWindow* win, int w, int h) {
  gtk_window_set_default_size(win, w, h);
  // The unmaximize configure may land after this callback; repeat once on the
  // next idle turn so the request is applied to the FLOATING window.
  struct R { GtkWindow* win; int w; int h; };
  R* r = new R{win, w, h};
  g_idle_add([](gpointer p) -> gboolean {
    R* rr = static_cast<R*>(p);
    gtk_window_set_default_size(rr->win, rr->w, rr->h);
    delete rr;
    return G_SOURCE_REMOVE;
  }, r);
}

void do_window_action(webview_t w, WindowAction a) {
  if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
    std::fprintf(stderr, "[webview] window_action=%d\n", static_cast<int>(a));
  }
  GtkWindow* win = static_cast<GtkWindow*>(webview_get_window(w));
  if (!win) return;
  switch (a) {
    case WindowAction::kMinimize: gtk_window_minimize(win); break;
    case WindowAction::kToggleMaximize:
      if (gtk_window_is_maximized(win)) {
        gtk_window_unmaximize(win);
        // Ask for the floating size on every platform. On Wayland GTK applies
        // it to the shown window (the compositor otherwise keeps the maximized
        // size); on X11 a shown window ignores the default size, and the WM's
        // own unmaximize restores size+position. So this needs no GDK backend
        // header or display-type check.
        if (g_restore_w > 0 && g_restore_h > 0) {
          restore_floating_size(win, g_restore_w, g_restore_h);
        }
      } else {
        int w = gtk_widget_get_width(GTK_WIDGET(win));
        int h = gtk_widget_get_height(GTK_WIDGET(win));
        if (w > 0 && h > 0) {
          g_restore_w = w;
          g_restore_h = h;
        }
        gtk_window_maximize(win);
      }
      break;
    case WindowAction::kClose: gtk_window_close(win); break;
  }
}

// The left handle/title strip is moved by the GTK gesture (it has the real
// event sequence and timestamp Wayland wants). The merged top band's empty
// fill has no gesture rectangle, so a page-side press there starts the move
// explicitly; skip presses already inside the gesture rectangle to avoid a
// double move.
void begin_move(webview_t w) {
  GtkWidget* widget = GTK_WIDGET(webview_get_window(w));
  if (!widget) return;
  GtkNative* native = gtk_widget_get_native(widget);
  if (!native) return;
  GdkSurface* surface = gtk_native_get_surface(native);
  if (!surface || !GDK_IS_TOPLEVEL(surface)) return;
  GdkSeat* seat = gdk_display_get_default_seat(gtk_widget_get_display(widget));
  GdkDevice* device = seat ? gdk_seat_get_pointer(seat) : nullptr;
  if (!device) return;
  double x = 0, y = 0;
  gdk_surface_get_device_position(surface, device, &x, &y, nullptr);
  const bool in_gesture =
      g_drag_h > 0 && y >= g_drag_y && y < g_drag_y + g_drag_h &&
      x >= g_drag_x && (g_drag_w <= 0 || x < g_drag_x + g_drag_w);
  if (in_gesture) return;
  gdk_toplevel_begin_move(GDK_TOPLEVEL(surface), device, 1, x, y,
                          GDK_CURRENT_TIME);
}

void begin_resize(webview_t w, int edge) {
  if (!g_frameless_active) return;
  // Same guard as the Win32 path: a maximized window has no draggable edge, and
  // gdk_toplevel_begin_resize on one leaves it in a bogus size.
  if (is_maximized(w)) return;
  GdkSurfaceEdge se;
  switch (edge) {
    case 10: se = GDK_SURFACE_EDGE_WEST; break;       // HTLEFT
    case 11: se = GDK_SURFACE_EDGE_EAST; break;       // HTRIGHT
    case 12: se = GDK_SURFACE_EDGE_NORTH; break;      // HTTOP
    case 13: se = GDK_SURFACE_EDGE_NORTH_WEST; break; // HTTOPLEFT
    case 14: se = GDK_SURFACE_EDGE_NORTH_EAST; break; // HTTOPRIGHT
    case 15: se = GDK_SURFACE_EDGE_SOUTH; break;      // HTBOTTOM
    case 16: se = GDK_SURFACE_EDGE_SOUTH_WEST; break; // HTBOTTOMLEFT
    case 17: se = GDK_SURFACE_EDGE_SOUTH_EAST; break; // HTBOTTOMRIGHT
    default: return;
  }
  GtkWidget* widget = GTK_WIDGET(webview_get_window(w));
  if (!widget) return;
  GtkNative* native = gtk_widget_get_native(widget);
  if (!native) return;
  GdkSurface* surface = gtk_native_get_surface(native);
  if (!surface || !GDK_IS_TOPLEVEL(surface)) return;
  GdkSeat* seat = gdk_display_get_default_seat(gtk_widget_get_display(widget));
  GdkDevice* device = seat ? gdk_seat_get_pointer(seat) : nullptr;
  if (!device) return;
  double x = 0, y = 0;
  gdk_surface_get_device_position(surface, device, &x, &y, nullptr);
  gdk_toplevel_begin_resize(GDK_TOPLEVEL(surface), se, device, 1, x, y,
                            GDK_CURRENT_TIME);
}

#endif  // platform

class WebViewDom : public IDom {
 public:
  WebViewDom(webview_t w) : w_(w) {
    g_dom = this;
    // The glue is already installed by webview_install_glue() (called before
    // the first document load); binding the callbacks is all that is left.
    install_bindings();
    call("root", 0, 0, "", "");
    // Node 1 is the root. Slots are a MAP, not a vector indexed by a monotonic
    // id: the old vector grew forever because ids are never reused. A long
    // session created tens of millions of nodes; the vector alone reached tens
    // of GB and exhausted the system commit (Event 2004: flashsight-webview.exe
    // at 54-59 GB). Only LIVE nodes need a slot.
    slots_[1].valid = true;
    probe();
  }

  ~WebViewDom() override {
    if (g_dom == this) g_dom = nullptr;
  }

  // ---- native window chrome ----------------------------------------------
  WindowCaps window_caps() const override {
    WindowCaps c;
    c.frameless_supported = webview_frameless_supported();
    c.frameless_default = webview_frameless_default();
    c.frameless = g_frameless_active;
    c.is_maximized = is_maximized(w_);
    return c;
  }
  void window_action(WindowAction a) override { do_window_action(w_, a); }
  void begin_window_move() override { begin_move(w_); }
  void begin_window_resize(int edge) { begin_resize(w_, edge); }
  void set_window_drag_region(int x, int y, int w, int h) override {
    g_drag_x = x;
    g_drag_y = y;
    g_drag_w = w;
    g_drag_h = h;
  }
  bool set_frameless(bool on) override {
    if (!webview_frameless_supported()) return false;
    webview_apply_frameless(w_, on);
    return true;
  }
  void set_window_maximized(bool on) override {
    // The edge bands live IN the page: they hit-test a 5px border themselves and
    // ask the host for a resize. A maximized window has no draggable border, so
    // they have to be told - otherwise hovering the edge of a maximized window
    // started a resize the window cannot honour. The glue may not be installed
    // yet (this is polled from pump before the first render), hence the guard.
    if (maximized_ == on) return;
    maximized_ = on;
    webview_eval(w_, on ? "window.__fsSetEdgeMaximized && window.__fsSetEdgeMaximized(1)"
                        : "window.__fsSetEdgeMaximized && window.__fsSetEdgeMaximized(0)");
  }

  // ---- structure ---------------------------------------------------------

  Node create_element(const std::string& tag) override {
    uint64_t id = alloc();
    enqueue("create", static_cast<int>(id), 0, tag, "");
    return Node{id};
  }
  Node create_text(const std::string& text) override {
    uint64_t id = alloc();
    enqueue("text", static_cast<int>(id), 0, text, "");
    Slot& s = slots_[id];
    s.is_text = true;
    s.text = text;
    return Node{id};
  }
  void append(Node parent, Node child) override {
    enqueue("append", idx(parent), idx(child), "", "");
  }
  void insert_before(Node parent, Node child, Node ref) override {
    // `ref` travels in slot `a` (the glue's signature is (op, i, j, a, b) and
    // `j` is the child). Dropping it here made every reorder append to the end
    // instead of inserting at the anchor - which reads as "the page went blank"
    // once the diff starts moving keyed children around.
    enqueue("insertBefore", idx(parent), idx(child), std::to_string(idx(ref)), "");
  }
  void remove(Node node) override {
    if (!node.valid()) return;
    enqueue("remove", idx(node), 0, "", "");
    // Erase the slot. Keeping a default Slot in a vector indexed by node id was
    // the unbounded growth; a map drops the entry completely.
    slots_.erase(node.id);
    // A popup that is gone must not keep its dismissal callback alive either.
    std::map<uint64_t, int>::iterator ob = outside_by_node_.find(node.id);
    if (ob != outside_by_node_.end()) {
      outside_cbs_.erase(ob->second);
      outside_by_node_.erase(ob);
    }
    if (focused_ == node.id) focused_ = 0;
  }
  void clear(Node parent) override { enqueue("clear", idx(parent), 0, "", ""); }

  // ---- content / attributes ---------------------------------------------

  void set_text(Node node, const std::string& text) override {
    enqueue("textSet", idx(node), 0, text, "");
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    if (it != slots_.end()) it->second.text = text;
  }
  void set_html(Node node, const std::string& html) override {
    enqueue("html", idx(node), 0, html, "");
  }
  void set_attr(Node node, const std::string& key, const std::string& value) override {
    enqueue("attr", idx(node), 0, key, value);
    if (key != "value") return;
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    if (it != slots_.end()) it->second.value = value;
  }
  void remove_attr(Node node, const std::string& key) override {
    enqueue("attrRemove", idx(node), 0, key, "");
    if (key != "value") return;
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    if (it != slots_.end()) it->second.value.clear();
  }
  void set_style(Node node, const std::string& key, const std::string& value) override {
    enqueue("style", idx(node), 0, key, value);
  }
  void set_visible(Node node, bool visible) override {
    enqueue("visible", idx(node), 0, visible ? "1" : "0", "");
  }
  std::string get_value(Node node) override {
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    return it == slots_.end() ? std::string() : it->second.value;
  }
  bool is_focused(Node node) override { return focused_ == node.id; }

  // ---- events ------------------------------------------------------------

  void on(Node node, EventKind kind, int handler_id) override {
    enqueue("bind", idx(node), 0, std::to_string(static_cast<int>(kind)),
            std::to_string(handler_id));
  }
  void off(Node node, EventKind kind) override {
    enqueue("unbind", idx(node), 0, std::to_string(static_cast<int>(kind)), "");
  }

  // ---- splitters / popovers / tab drag -----------------------------------

  void bind_splitter(Node splitter, Node side,
                     std::function<void(int)> on_resize) override {
    bind_drag("split", splitter, side, on_resize, split_cbs_);
  }
  void bind_vsplitter(Node splitter, Node panel,
                      std::function<void(int)> on_resize) override {
    bind_drag("vsplit", splitter, panel, on_resize, vsplit_cbs_);
  }
  void bind_nav_splitter(Node splitter, Node nav,
                         std::function<void(int)> on_resize) override {
    bind_drag("navsplit", splitter, nav, on_resize, nav_split_cbs_);
  }
  void bind_tab_drag(Node strip, std::function<void(const std::string&)> cb) override {
    // Keyed by the STRIP node: two strips (top tabs, side panel) bind every
    // render, and a per-call sequence would grow the map forever. The old code
    // passed 0 as the callback id and kept one callback slot, so JS saw an empty
    // id, never posted the drop, and a second strip overwrote the first.
    int node_id = idx(strip);
    tab_drag_cbs_[node_id] = cb;
    // The glue reads the id from the STRING argument (`parseInt(a)`), exactly
    // like the splitter bindings.
    call("tabDrag", node_id, 0, std::to_string(node_id), "");
  }
  void place_popup(Node popup, Node anchor) override {
    call("placePopup", idx(popup), idx(anchor), "", "");
  }
  void bind_outside_click(Node popup, std::function<void()> cb) override {
    // ONE callback per popup, keyed by the popup node. A single slot meant the
    // last binding won: with a model picker open and a context menu opened on
    // top, the picker's dismissal callback was overwritten by the menu's.
    //
    // This is called on EVERY render while a popup is open, so the REPLACEMENT
    // matters: the map used to keep the previous callback for the same node
    // forever - one std::function per frame, per open popup, for the life of
    // the window.
    std::map<uint64_t, int>::iterator old = outside_by_node_.find(popup.id);
    int id;
    if (old != outside_by_node_.end()) {
      // KEEP the id for this popup node. A render used to mint a new id every
      // frame; a dismissal deferred by one tick then referenced an erased
      // callback and silently did nothing. Updating the callback in place makes
      // the binding survive repaints.
      id = old->second;
    } else {
      id = ++outside_seq_;
      outside_by_node_[popup.id] = id;
    }
    if (cb) {
      outside_cbs_[id] = std::move(cb);
    } else {
      outside_cbs_.erase(id);
    }
    call("outside", idx(popup), 0, std::to_string(id), "");
  }

  // ---- drop zone ---------------------------------------------------------

  void bind_drop_zone(
      Node node,
      std::function<void(const std::string&, const std::string&)> cb) override {
    drop_cb_ = cb;
    // Bind ONCE per root node: this is a document/window listener, and rebinding
    // it every render cost one synchronous ExecuteScript per frame. The callback
    // itself is refreshed above, so the existing listener stays correct.
    if (drop_bound_ && drop_node_.id == node.id) return;
    drop_node_ = node;
    drop_bound_ = true;
    call("dropZone", idx(node), 0, "", "");
  }

  // ---- keyboard ----------------------------------------------------------

  void bind_global_key(std::function<void(const std::string&)> cb) override {
    global_key_cb_ = cb;
    if (global_key_bound_) return;
    global_key_bound_ = true;
    call("globalKey", 0, 0, "", "");
  }
  void bind_key_input(Node node, std::function<void(const KeyInput&)> cb) override {
    key_input_cb_ = cb;
    call("keyInput", idx(node), 0, "", "");
  }
  void focus(Node node) override {
    flush();  // the node may have just been created in this frame's batch
    call("focus", idx(node), 0, "", "");
  }

  // ---- terminal geometry -------------------------------------------------

  void bind_cell_size(Node node, std::function<void(int, int)> cb) override {
    cell_cb_ = cb;
    call("cellSize", idx(node), 0, "", "");
  }
  void bind_scroll_pin(Node node, std::function<void(bool)> cb) override {
    scroll_pin_cb_ = cb;
    // "1" is an ENABLE flag, not an id: this adapter keeps ONE callback per kind.
    // Passing "" made the glue's `parseInt(a)||0` produce 0, and the listener
    // bailed out on `if (!el.__fsPinCb) return` - so a terminal never reported
    // "at the end" in the desktop build.
    call("scrollPin", idx(node), 0, "1", "");
  }
  void scroll_to_bottom(Node node) override {
    call("scrollBottom", idx(node), 0, "", "");
  }
  // Measurement is not available synchronously here (the adapter reads a
  // one-frame-behind mirror), so message anchoring falls back to pixels.
  void scroll_into_view(Node node) override {
    call("scrollIntoView", idx(node), 0, "", "");
  }
  void scroll_item_into_view(Node node) override {
    call("scrollItemIntoView", idx(node), 0, "", "");
  }
  void bind_scroll_edges(Node node,
                         std::function<void(bool, bool)> cb) override {
    scroll_edges_cb_ = cb;
    // Same flag contract as scrollPin. Without it the scroll listener returned
    // immediately: no edges, no mirrored offset, so 回到顶部/加载更早 and the
    // remember-the-position-on-tab-switch path were all dead in webview.
    call("scrollEdges", idx(node), 0, "1", "");
  }
  int scroll_top(Node node) override {
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    return it == slots_.end() ? 0 : it->second.scroll_top;
  }
  void set_scroll_top(Node node, int top) override {
    call("scrollTop", idx(node), 0, std::to_string(top), "");
    // Mirror the write HERE, synchronously. This adapter cannot read the live
    // offset back (the push is async), so without this the mirror stayed at the
    // previous value until the next scroll event arrived - and a tab switch
    // saves the offset by reading exactly this. Switching away right after a
    // restore therefore persisted the OLD position, which is the "滚动状态没保存"
    // report. The wasm adapter reads el.scrollTop directly and never had this.
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    if (it != slots_.end()) it->second.scroll_top = top;
  }
  int scroll_height(Node node) override {
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    return it == slots_.end() ? 0 : it->second.scroll_height;
  }
  int client_height(Node node) override {
    std::map<uint64_t, Slot>::iterator it = slots_.find(node.id);
    return it == slots_.end() ? 0 : it->second.client_height;
  }

  // ---- clipboard / files -------------------------------------------------

  bool copy_selection() override {
    // The styled write happens in JS (ClipboardItem); a plain fallback comes
    // back through fs_ui_copy_plain -> on_copy_plain -> copy_text().
    call("copySelection", 0, 0, "", "");
    return true;
  }
  void copy_text(const std::string& text) override {
#ifdef _WIN32
    // Copy in-process. The JS path used navigator.clipboard.writeText (a
    // Promise whose rejection was not caught) and a document.execCommand
    // fallback that WebView2 often refuses when the gesture crossed the C++
    // round trip - so the copy buttons did nothing in the native window.
    const int need = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                           static_cast<int>(text.size()),
                                           nullptr, 0);
    if (need >= 0 && ::OpenClipboard(nullptr)) {
      ::EmptyClipboard();
      HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE,
                                  (static_cast<size_t>(need) + 1) * sizeof(wchar_t));
      if (mem) {
        wchar_t* dst = static_cast<wchar_t*>(::GlobalLock(mem));
        if (dst) {
          if (need > 0) {
            ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                  static_cast<int>(text.size()), dst, need);
          }
          dst[need] = L'\0';
          ::GlobalUnlock(mem);
          if (::SetClipboardData(CF_UNICODETEXT, mem)) mem = nullptr;
        }
        if (mem) ::GlobalFree(mem);
      }
      ::CloseClipboard();
      return;
    }
#endif
    call("copy", 0, 0, text, "");
  }
  void open_url(const std::string& url) override {
#ifdef _WIN32
    ::ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    std::string cmd = "open \"" + url + "\" >/dev/null 2>&1 &";
    const int rc = std::system(cmd.c_str());
    (void)rc;
#else
    std::string cmd = "xdg-open \"" + url + "\" >/dev/null 2>&1 &";
    const int rc = std::system(cmd.c_str());
    (void)rc;
#endif
  }
  bool exec_edit(const std::string& command) override {
    // document.execCommand is deprecated but is the only synchronous way to
    // drive the browser's edit pipeline. "paste" is refused by the engine, so it
    // goes through the async clipboard API instead.
    call("execEdit", 0, 0, command, "");
    if (command == "paste") call("pasteClip", 0, 0, "", "");
    return true;
  }
  std::string read_clipboard_text() override {
#ifdef _WIN32
    // WebView2 refuses script-initiated clipboard READS (the menu click's user
    // gesture is lost across the C++ round trip), so the native app reads the
    // Win32 clipboard and inserts the text itself.
    if (!::OpenClipboard(nullptr)) return std::string();
    std::string out;
    HANDLE h = ::GetClipboardData(CF_UNICODETEXT);
    if (h) {
      const wchar_t* w = static_cast<const wchar_t*>(::GlobalLock(h));
      if (w) {
        out = wide_to_utf8_win(std::wstring(w));
        ::GlobalUnlock(h);
      }
    }
    ::CloseClipboard();
    return out;
#else
    return std::string();
#endif
  }
  std::string debug_stats() const override {
    char buf[192];
    std::snprintf(buf, sizeof(buf),
                  "dom_slots=%zu dom_nodes_made=%llu dom_batch=%zu "
                  "dom_handlers=%zu",
                  slots_.size(), static_cast<unsigned long long>(next_id_ - 2),
                  batch_.size(), bus().size());
    return std::string(buf);
  }

  void insert_text_at_caret(const std::string& text) override {
    call("insertText", 0, 0, text, "");
  }
  void set_text_caret(Node node, int pos) override {
    if (!node.valid()) return;
    call("setCaret", idx(node), pos, "", "");
  }
  void bind_file_picker(Node node, const std::string& pid,
                        std::function<void(const std::string&)> cb) override {
    file_pick_cb_ = cb;
    call("filePicker", idx(node), 0, pid, "");
  }

  // ---- animation ---------------------------------------------------------

  void play_animation(Node node, const std::string& cls) override {
    // The exit path sets style/class and then plays: those writes are in the
    // batch, and the animation must start with them already applied.
    flush();
    call("animation", idx(node), 0, cls, "");
  }
  void schedule(int ms, std::function<void()> cb) override {
    if (!cb) return;
    int id = ++sched_seq_;
    sched_cbs_[id] = std::move(cb);
    call("timeout", 0, 0, std::to_string(id), std::to_string(ms));
  }
  bool supports_exit_animations() const override { return true; }

  // Ship the buffered DOM writes as ONE JSON-array batch. Called at the end of a
  // render (UiApp::render) and whenever a direct call must observe the patched
  // DOM. The array is capped so a single ExecuteScript never carries a whole
  // huge transcript; each op is caught individually on the JS side.
  void flush() override {
    if (batch_.empty()) return;
    std::string js = "globalThis.__fsDomBatch([";
    js += batch_;
    js += "])";
    // Defence in depth: ExecuteScript widens the whole script through
    // MultiByteToWideChar; ONE invalid byte anywhere makes the entire batch a
    // no-op (the template-grid symptom). The producing code must be fixed too,
    // but the transport must not lose a whole frame over one bad string.
    if (!utf8::valid(js)) js = utf8::sanitize(js);
    if (std::getenv("FS_UI_EVENT_DEBUG")) {
      if (FILE* f = std::fopen("C:\\aaa\\FlashSight\\temp\\fs_event.log", "a")) {
        std::fprintf(f, "[batch] ops_bytes=%d js_bytes=%d head=%.600s\n",
                     static_cast<int>(batch_.size()), static_cast<int>(js.size()),
                     js.c_str());
        std::fclose(f);
      }
      if (FILE* f = std::fopen("C:\\aaa\\FlashSight\\temp\\batch_last.js", "wb")) {
        std::fwrite(js.data(), 1, js.size(), f);
        std::fclose(f);
      }
    }
    webview_eval(w_, js.c_str());
    batch_.clear();
  }

  // ---- appearance --------------------------------------------------------

  void set_appearance(const Appearance& a) override {
    std::string packed = a.mode + "\x1f" + a.font + "\x1f" + a.mono + "\x1f" +
                         std::to_string(a.font_size) + "\x1f" + a.tabs + "\x1f" +
                         (a.code_highlight ? "1" : "0") + "\x1f" + a.style + "\x1f" +
                         a.accent;
    call("appearance", 0, 0, a.palette, packed);
  }

  void set_user_css(const std::string& css) override {
    call("userCss", 0, 0, css, std::string());
  }

  // ---- root / identity ---------------------------------------------------

  Node root() override { return Node{1}; }
  const char* backend_name() const override { return "webview"; }

  // ---- callbacks from the JS glue (called by the trampolines below) -------

  void on_fire(int hid, const std::string& v) {
    if (hid <= -1) {
      // Answer to probe()/probe_deep(): only interesting when debugging, and
      // it would otherwise be noise on every normal start.
      if (getenv("FS_UI_WEBVIEW_DEBUG")) {
        std::fprintf(stderr, "[webview] probe %d: %s\n", hid, v.c_str());
      }
      return;
    }
    if (getenv("FS_UI_WEBVIEW_DEBUG")) {
      std::fprintf(stderr, "[webview] fire hid=%d value=%.60s\n", hid, v.c_str());
      if (FILE* f = std::fopen("C:\\aaa\\FlashSight\\temp\\fs_event.log", "a")) {
        std::fprintf(f, "fire hid=%d value=%.40s\n", hid, v.c_str());
        std::fclose(f);
      }
    }
    bus().fire(hid, v);
  }

  void on_push(const std::string& what, int id, const std::string& v) {
    if (id <= 0) return;
    std::map<uint64_t, Slot>::iterator sit =
        slots_.find(static_cast<uint64_t>(id));
    if (sit == slots_.end()) return;
    Slot& s = sit->second;
    if (what == "value") {
      s.value = v;
    } else if (what == "focus") {
      if (v == "1") {
        focused_ = static_cast<uint64_t>(id);
      } else if (focused_ == static_cast<uint64_t>(id)) {
        focused_ = 0;
      }
    } else if (what == "scroll") {
      size_t p1 = v.find('\x1f');
      size_t p2 = p1 == std::string::npos ? p1 : v.find('\x1f', p1 + 1);
      if (p1 != std::string::npos) {
        s.scroll_top = std::atoi(v.substr(0, p1).c_str());
        if (p2 != std::string::npos) {
          s.scroll_height = std::atoi(v.substr(p1 + 1, p2 - p1 - 1).c_str());
          s.client_height = std::atoi(v.substr(p2 + 1).c_str());
        }
      }
    }
  }

  void on_scroll_pin(int at_bottom) {
    if (scroll_pin_cb_) scroll_pin_cb_(at_bottom != 0);
  }
  void on_scroll_edges(int at_top, int at_bottom) {
    if (scroll_edges_cb_) scroll_edges_cb_(at_top != 0, at_bottom != 0);
  }
  void on_timeout(int id) {
    std::map<int, std::function<void()> >::iterator it = sched_cbs_.find(id);
    if (it == sched_cbs_.end()) return;
    std::function<void()> fn = it->second;
    sched_cbs_.erase(it);
    fn();
  }
  void on_key_input(const std::string& json) {
    if (!key_input_cb_) return;
    KeyInput k;
    try {
      Json j = Json::parse(json);
      k.key = jsonutil::get<std::string>(j, "key", "");
      k.text = jsonutil::get<std::string>(j, "text", "");
      k.ctrl = jsonutil::get<bool>(j, "ctrl", false);
      k.alt = jsonutil::get<bool>(j, "alt", false);
      k.shift = jsonutil::get<bool>(j, "shift", false);
      k.meta = jsonutil::get<bool>(j, "meta", false);
      k.paste = jsonutil::get<bool>(j, "paste", false);
    } catch (...) {
      return;
    }
    key_input_cb_(k);
  }
  void on_cell_size(int cols, int rows) {
    if (cell_cb_) cell_cb_(cols, rows);
  }
  void on_drop(const std::string& kind, const std::string& value) {
    if (drop_cb_) drop_cb_(kind, value);
  }
  void on_split(int cb_id, int size, bool vertical) {
    std::map<int, std::function<void(int)> >& m =
        vertical ? vsplit_cbs_ : split_cbs_;
    std::map<int, std::function<void(int)> >::iterator it = m.find(cb_id);
    if (it != m.end() && it->second) it->second(size);
  }
  void on_nav_split(int cb_id, int size) {
    std::map<int, std::function<void(int)> >::iterator it =
        nav_split_cbs_.find(cb_id);
    if (it != nav_split_cbs_.end() && it->second) it->second(size);
  }
  void on_tab_drag(int cb_id, const std::string& pair) {
    std::map<int, std::function<void(const std::string&)> >::iterator it =
        tab_drag_cbs_.find(cb_id);
    if (it != tab_drag_cbs_.end() && it->second) it->second(pair);
  }
  void on_outside(int cb_id) {
    std::map<int, std::function<void()> >::iterator it = outside_cbs_.find(cb_id);
    if (it == outside_cbs_.end() || !it->second) return;
    std::function<void()> fn = it->second;
    // Erase BEFORE calling: the callback tears the popup down, and a second
    // press arriving (or the same press reaching another listener) must not run
    // it twice.
    outside_cbs_.erase(it);
    fn();
  }
  void on_file_pick(const std::string& json) {
    if (file_pick_cb_) file_pick_cb_(json);
  }
  void on_global_key(const std::string& key) {
    if (global_key_cb_) global_key_cb_(key);
  }

  // Each JS `post('fs_ui_x', [a,b,c])` arrives as a JSON array.
  void dispatch(const std::string& name, const std::string& json);

  webview_t handle() const { return w_; }

  static WebViewDom* g_dom;

 private:
  struct Slot {
    bool valid = false;
    bool is_text = false;
    std::string value;
    std::string text;
    int scroll_top = 0;
    int scroll_height = 0;
    int client_height = 0;
  };

  uint64_t alloc() {
    uint64_t id = next_id_++;
    slots_[id].valid = true;
    return id;
  }
  int idx(Node n) {
    std::map<uint64_t, Slot>::iterator it = slots_.find(n.id);
    return (n.valid() && it != slots_.end() && it->second.valid)
               ? static_cast<int>(n.id)
               : 0;
  }

  void call(const char* op, int i, int j, const std::string& a,
            const std::string& b) {
    // A direct call (bind/place/measure) must observe everything enqueued
    // before it.
    flush();
    std::string sa = utf8::valid(a) ? a : utf8::sanitize(a);
    std::string sb = utf8::valid(b) ? b : utf8::sanitize(b);
    std::string js = "globalThis.__fsDomCall(";
    js += js_str(op);
    js += "," + std::to_string(i) + "," + std::to_string(j) + ",";
    js += js_str(sa) + "," + js_str(sb) + ")";
    webview_eval(w_, js.c_str());
  }

  // Structural/content writes are collected as JSON tuples and shipped in
  // bounded batches. The old source-concatenation batch was abandoned because a
  // failure/truncation anywhere silently dropped the REST of the frame (the
  // provider-template grid bug). A JSON array + per-op try/catch does not have
  // that failure mode, and it prevents tens of thousands of ExecuteScript calls
  // from piling up in WebView2 when a large session is rebuilt.
  void enqueue(const char* op, int i, int j, const std::string& a,
               const std::string& b) {
    if (!batch_.empty()) batch_ += ',';
    batch_ += '[';
    batch_ += js_str(op);
    batch_ += ',';
    batch_ += std::to_string(i);
    batch_ += ',';
    batch_ += std::to_string(j);
    batch_ += ',';
    batch_ += js_str(a);
    batch_ += ',';
    batch_ += js_str(b);
    batch_ += ']';
    if (batch_.size() >= 256 * 1024) flush();
  }

  // Same, but reports whether the glue is actually present. Used once at
  // startup: a blank window is otherwise indistinguishable from a broken
  // adapter, and the only way to see inside is a script that writes back.
  void probe() {
    webview_eval(w_,
                 "try{fs_ui_fire(-1, typeof __fsDomCall);}catch(e){"
                 "try{fs_ui_fire(-2, 'ERR '+e);}catch(e2){}}");
  }

  // Diagnostics: report how many nodes/listeners the glue holds, and whether a
  // programmatic click reaches the app. Run with FS_UI_WEBVIEW_DEBUG=1.
  void probe_deep() {
    webview_eval(w_,
                 "(function(){"
                 "var S=globalThis.__fsDom;"
                 "if(!S){fs_ui_fire(-3,'no __fsDom');return;}"
                 "var nodes=0,binds=0;"
                 "for(var k in S.handlers){var h=S.handlers[k];"
                 "for(var q in h){if(h[q])binds++;}}"
                 "for(var i in S.nodes){if(S.nodes[i])nodes++;}"
                 "fs_ui_fire(-4,'nodes='+nodes+' binds='+binds);"
                 "var tabs=document.querySelectorAll('.title-btn');"
                 "fs_ui_fire(-5,'titleBtns='+tabs.length);"
                 "if(tabs.length>1){tabs[0].click();"
                 "fs_ui_fire(-6,'clicked 0 -> active='+"
                 "(document.querySelector('.title-btn.active')||{}).textContent);}"
                 "})()");
  }

  void bind_drag(const char* op, Node splitter, Node target,
                 std::function<void(int)> cb,
                 std::map<int, std::function<void(int)> >& table) {
    // The report travels back through the (async) post channel, so the id must
    // outlive a re-render: reuse the live entry's id instead of minting a new
    // one every frame, or a mouseup arriving after a render resolves to a dead
    // id and the width is silently dropped (DOM and state then disagree).
    // An empty callback is an unbind request: JS has to be told (id 0) or the
    // old listener keeps posting widths for a panel that is no longer shown.
    if (!cb) {
      table.clear();
      call(op, idx(splitter), idx(target), "0", "");
      return;
    }
    int id = table.empty() ? ++split_seq_ : table.begin()->first;
    table.clear();  // one live binding per axis, like the browser backend
    table[id] = std::move(cb);
    call(op, idx(splitter), idx(target), std::to_string(id), "");
  }

  void install_bindings();

  webview_t w_ = nullptr;
  std::map<uint64_t, Slot> slots_;
  // Buffered DOM writes for the current frame (see enqueue/flush).
  std::string batch_;
  uint64_t next_id_ = 2;
  uint64_t focused_ = 0;
  // Last maximized state the page was told about (see set_window_maximized).
  bool maximized_ = false;
  int split_seq_ = 0;
  int sched_seq_ = 0;
  std::map<int, std::function<void(int)> > split_cbs_;
  std::map<int, std::function<void(int)> > vsplit_cbs_;
  std::map<int, std::function<void(int)> > nav_split_cbs_;
  std::map<int, std::function<void(const std::string&)> > tab_drag_cbs_;
  std::map<int, std::function<void()> > sched_cbs_;
  std::function<void(const std::string&, const std::string&)> drop_cb_;
  Node drop_node_{0};
  bool drop_bound_ = false;
  std::function<void(const std::string&)> global_key_cb_;
  bool global_key_bound_ = false;
  std::function<void(const KeyInput&)> key_input_cb_;
  std::function<void(int, int)> cell_cb_;
  std::function<void(bool)> scroll_pin_cb_;
  std::function<void(bool, bool)> scroll_edges_cb_;
  // Outside-click dismissal, one entry per live popup (see bind_outside_click).
  std::map<int, std::function<void()> > outside_cbs_;
  std::map<uint64_t, int> outside_by_node_;  // popup node id -> callback id
  int outside_seq_ = 0;
  std::function<void(const std::string&)> file_pick_cb_;
};

WebViewDom* WebViewDom::g_dom = nullptr;

// ---------------------------------------------------------------------------
// Trampolines. webview needs plain C function pointers; each parses the JSON
// payload and forwards to the adapter.
//
// WIRE FORMAT: webview's `bind` exposes a JS function that takes POSITIONAL
// arguments (it does `params = [name].concat(arguments)` internally), so the
// C callback receives a JSON ARRAY of the arguments, e.g. `fs_ui_fire(hid, v)`
// arrives as `[hid, "v"]`. Do NOT pass one array as a single argument.
// ---------------------------------------------------------------------------
std::string arg_str(const Json& j, size_t i) {
  if (j.size() <= i) return std::string();
  if (j[i].is_string()) return j[i].get<std::string>();
  if (j[i].is_number_integer()) return std::to_string(j[i].get<long long>());
  return std::string();
}
int arg_int(const Json& j, size_t i) {
  if (j.size() <= i) return 0;
  if (j[i].is_number()) return j[i].get<int>();
  if (j[i].is_string()) return std::atoi(j[i].get<std::string>().c_str());
  return 0;
}

void cb_fire(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_fire(arg_int(j, 0), arg_str(j, 1));
  } catch (...) {
  }
}

void cb_push(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_push(arg_str(j, 0), arg_int(j, 1), arg_str(j, 2));
  } catch (...) {
  }
}

void cb_scroll_pin(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_scroll_pin(arg_int(j, 1));
  } catch (...) {
  }
}

void cb_scroll_edges(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_scroll_edges(arg_int(j, 1), arg_int(j, 2));
  } catch (...) {
  }
}

void cb_timeout(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_timeout(arg_int(j, 0));
  } catch (...) {
  }
}

void cb_key_input(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_key_input(arg_str(j, 1));
  } catch (...) {
  }
}

void cb_cell_size(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_cell_size(arg_int(j, 1), arg_int(j, 2));
  } catch (...) {
  }
}

void cb_drop(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_drop(arg_str(j, 1), arg_str(j, 2));
  } catch (...) {
  }
}

void cb_split(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_split(arg_int(j, 0), arg_int(j, 1), false);
  } catch (...) {
  }
}

void cb_vsplit(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_split(arg_int(j, 0), arg_int(j, 1), true);
  } catch (...) {
  }
}

void cb_nav_split(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_nav_split(arg_int(j, 0), arg_int(j, 1));
  } catch (...) {
  }
}

void cb_tab_drag(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_tab_drag(arg_int(j, 0), arg_str(j, 1));
  } catch (...) {
  }
}

void cb_outside(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_outside(arg_int(j, 0));
  } catch (...) {
  }
}

void cb_file_pick(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_file_pick(arg_str(j, 1));
  } catch (...) {
  }
}

void cb_global_key(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->on_global_key(arg_str(j, 0));
  } catch (...) {
  }
}

// The styled clipboard write was refused; the engine handed back the plain text
// so the host can put it on the clipboard itself (WebView2 cannot do it from a
// script-initiated path).
void cb_copy_plain(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->copy_text(arg_str(j, 0));
  } catch (...) {
  }
}
void cb_window_resize(const char* /*id*/, const char* req, void* /*arg*/) {
  WebViewDom* d = WebViewDom::g_dom;
  if (!d) return;
  try {
    Json j = Json::parse(req ? req : "[]");
    d->begin_window_resize(arg_int(j, 0));
  } catch (...) {
  }
}

void WebViewDom::install_bindings() {
  webview_bind(w_, "fs_ui_fire", cb_fire, nullptr);
  webview_bind(w_, "fs_ui_push", cb_push, nullptr);
  webview_bind(w_, "fs_ui_scroll_pin", cb_scroll_pin, nullptr);
  webview_bind(w_, "fs_ui_scroll_edges", cb_scroll_edges, nullptr);
  webview_bind(w_, "fs_ui_timeout", cb_timeout, nullptr);
  webview_bind(w_, "fs_ui_key_input", cb_key_input, nullptr);
  webview_bind(w_, "fs_ui_cell_size", cb_cell_size, nullptr);
  webview_bind(w_, "fs_ui_drop", cb_drop, nullptr);
  webview_bind(w_, "fs_ui_split", cb_split, nullptr);
  webview_bind(w_, "fs_ui_vsplit", cb_vsplit, nullptr);
  webview_bind(w_, "fs_ui_nav_split", cb_nav_split, nullptr);
  webview_bind(w_, "fs_ui_tab_drag", cb_tab_drag, nullptr);
  webview_bind(w_, "fs_ui_outside", cb_outside, nullptr);
  webview_bind(w_, "fs_ui_file_pick", cb_file_pick, nullptr);
  webview_bind(w_, "fs_ui_key", cb_global_key, nullptr);
  webview_bind(w_, "fs_ui_resize", cb_window_resize, nullptr);
  webview_bind(w_, "fs_ui_copy_plain", cb_copy_plain, nullptr);
}

}  // namespace

// Install the JS glue. MUST be called BEFORE the first set_html/navigate:
// webview_init() registers a script that runs when a document is created, so
// a document loaded earlier never sees it (every call would then silently hit
// an undefined `__fsDomCall` and the page stays blank).
void webview_install_glue(webview_t w) {
#if !defined(__APPLE__)
  // Frameless windows need real edges because the frame is gone; macOS keeps
  // its native frame and opts out.
  webview_init(w, kResizeInitJs);
  // The setting can already be applied at this point (the host does the window
  // chrome before installing the glue); the edge bands read the current value.
  webview_init(w, g_frameless_active ? "window.__fsFrameless=1;"
                                     : "window.__fsFrameless=0;");
#endif
  webview_init(w, kGlueJs);
  // A new document resets the page-side state, and the adapter only pushes a
  // CHANGE (see set_window_maximized). Seed the real value here so a reload of
  // an already-maximized window does not resurrect the resize bands.
  webview_init(w, webview_window_is_maximized(w) ? "window.__fsMaximized=1;"
                                                 : "window.__fsMaximized=0;");
  webview_eval(w, kPostJs);
}

IDom* make_webview_dom(webview_t w) { return new WebViewDom(w); }

// Diagnostics entry (FS_UI_WEBVIEW_DEBUG=1): dump the glue's view of the page
// and simulate a click on the first title button.
void webview_debug_probe(webview_t w, void* /*dom*/) {
  webview_eval(w,
      "(function(){"
      "var S=globalThis.__fsDom;"
      "if(!S){fs_ui_fire(-3,'no __fsDom');return;}"
      "var nodes=0,binds=0;"
      "for(var k in S.handlers){var h=S.handlers[k];"
      "for(var q in h){if(h[q])binds++;}}"
      // nodes is a MAP keyed by id, not an array: the old S.nodes.length loop
      // counted zero forever and made a fully built UI look empty.
      "for(var k in S.nodes){if(S.nodes[k])nodes++;}"
      "var root=document.getElementById('fs-root');"
      "fs_ui_fire(-4,'nodes='+nodes+' binds='+binds+' rootChildren='+"
      "(root?root.children.length:-1)+' bodyLen='+document.body.innerHTML.length+"
      "' text='+(document.body.innerText||'').slice(0,100).replace(/\\s+/g,' '));"
      "var t=document.querySelectorAll('.title-btn');"
      "fs_ui_fire(-5,'titleBtns='+t.length);"
      "if(t.length>1){t[0].click();"
      "var a=document.querySelector('.title-btn.active');"
      "fs_ui_fire(-6,'after click active='+(a?a.textContent:'?'));}"
      "})()");
}

// ---- frameless window (public wrappers) -----------------------------------
// Declared at fs::ui scope at the top of the file; the host calls them before
// WebViewDom exists, so they cannot live on the adapter.
bool webview_frameless_supported() {
#if defined(__APPLE__)
  return false;  // macOS keeps its native title bar (explicitly out of scope)
#else
  return true;   // Win32 + GTK4 (X11 and Wayland)
#endif
}

bool webview_frameless_default() { return webview_frameless_supported(); }

void webview_apply_frameless(webview_t w, bool on) {
  g_frameless_active = on;
  apply_frameless(w, on);
  // If a document already exists, tell the edge bands about the new state; a
  // call made before navigation is harmless because install_glue seeds the
  // value as an init script.
  webview_eval(w, on ? "window.__fsFrameless=1" : "window.__fsFrameless=0");
}

bool webview_window_is_maximized(webview_t w) { return is_maximized(w); }

void webview_window_action(webview_t w, WindowAction a) {
  do_window_action(w, a);
}

void webview_begin_window_move(webview_t w) { begin_move(w); }

}  // namespace ui
}  // namespace fs

#endif  // FS_UI_WEBVIEW
