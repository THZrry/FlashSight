// ui_dom_null.cpp - NullDom: call-logging DOM used by the native build and tests.
#include "ui_dom.hpp"

#include <algorithm>
#include <map>
#include <sstream>

namespace fs {
namespace ui {

const char* event_kind_name(EventKind k) {
  switch (k) {
    case EventKind::kClick: return "click";
    case EventKind::kInput: return "input";
    case EventKind::kChange: return "change";
    case EventKind::kKeyDown: return "keydown";
    case EventKind::kKeyEnter: return "keyenter";
    case EventKind::kSubmit: return "submit";
    case EventKind::kDblClick: return "dblclick";
    case EventKind::kContextMenu: return "contextmenu";
    case EventKind::kScroll: return "scroll";
    case EventKind::kMouseEnter: return "mouseenter";
    case EventKind::kMouseLeave: return "mouseleave";
    case EventKind::kBlur: return "blur";
    case EventKind::kAuxClick: return "auxclick";
    case EventKind::kMouseDown: return "mousedown";
  }  return "?";
}

// ---- tree model (per instance, kept in Impl so tests are isolated) ----
struct NullDom::Impl {
  struct FakeNode {
    std::string tag;
    std::string text;
    // Markup written with set_html. Kept apart from `text` so a test can tell
    // "the app wrote a string" from "the app wrote escaped text".
    std::string html;
    std::vector<std::pair<std::string, std::string> > attrs;
    std::vector<uint64_t> children;
    uint64_t parent = 0;
    bool visible = true;
  };
  std::map<uint64_t, FakeNode> nodes;

  static void set_attr_f(FakeNode& n, const std::string& k, const std::string& v) {
    for (size_t i = 0; i < n.attrs.size(); ++i) {
      if (n.attrs[i].first == k) {
        n.attrs[i].second = v;
        return;
      }
    }
    n.attrs.push_back(std::make_pair(k, v));
  }

  static std::string attr_str(const FakeNode& n) {
    std::string s;
    for (size_t i = 0; i < n.attrs.size(); ++i) {
      if (n.attrs[i].second.empty()) continue;
      s += " " + n.attrs[i].first + "=\"" + n.attrs[i].second + "\"";
    }
    return s;
  }

  void dump_rec(std::ostringstream& os, uint64_t id, int depth) const {
    std::map<uint64_t, FakeNode>::const_iterator it = nodes.find(id);
    if (it == nodes.end()) return;
    const FakeNode& n = it->second;
    os << std::string(static_cast<size_t>(depth) * 2, ' ');
    if (n.tag == "#text") {
      os << "\"" << n.text << "\"\n";
    } else {
      os << "<" << n.tag << attr_str(n) << ">";
      if (!n.visible) os << " (hidden)";
      os << "\n";
      // innerHTML is shown as its own line: it is content, not an attribute, and
      // tests search the dump for the markup (token classes) it contains.
      if (!n.html.empty()) {
        os << std::string(static_cast<size_t>(depth + 1) * 2, ' ') << n.html << "\n";
      }
    }
    for (size_t i = 0; i < n.children.size(); ++i) dump_rec(os, n.children[i], depth + 1);
  }
};

NullDom::NullDom() : impl_(new Impl()) {
  // materialize the root (id 1) so dump() always has an anchor
  Impl::FakeNode r;
  r.tag = "#root";
  impl_->nodes[1] = r;
}

NullDom::~NullDom() {}

void NullDom::window_action(WindowAction a) {
  const char* name = a == WindowAction::kMinimize
                         ? "minimize"
                         : (a == WindowAction::kToggleMaximize ? "toggleMaximize"
                                                               : "close");
  if (a == WindowAction::kToggleMaximize) {
    window_caps_.is_maximized = !window_caps_.is_maximized;
  }
  window_actions_.push_back(a);
  calls_.push_back(Call{"window_action", 0, name});
}

void NullDom::set_window_drag_region(int x, int y, int w, int h) {
  calls_.push_back(Call{"set_window_drag_region", 0,
                        std::to_string(x) + "," + std::to_string(y) + "," +
                            std::to_string(w) + "," + std::to_string(h)});
}

bool NullDom::set_frameless(bool on) {
  if (!window_caps_.frameless_supported) return false;
  window_caps_.frameless = on;
  calls_.push_back(Call{"set_frameless", 0, on ? "1" : "0"});
  return true;
}

Node NullDom::create_element(const std::string& tag) {
  Node n{next_id_++};
  Impl::FakeNode f;
  f.tag = tag;
  impl_->nodes[n.id] = f;
  calls_.push_back(Call{"create_element", n.id, tag});
  return n;
}

Node NullDom::create_text(const std::string& text) {
  Node n{next_id_++};
  Impl::FakeNode f;
  f.tag = "#text";
  f.text = text;
  impl_->nodes[n.id] = f;
  calls_.push_back(Call{"create_text", n.id, text});
  return n;
}

void NullDom::append(Node parent, Node child) {
  std::map<uint64_t, Impl::FakeNode>::iterator p = impl_->nodes.find(parent.id);
  if (p != impl_->nodes.end()) p->second.children.push_back(child.id);
  std::map<uint64_t, Impl::FakeNode>::iterator c = impl_->nodes.find(child.id);
  if (c != impl_->nodes.end()) c->second.parent = parent.id;
  calls_.push_back(Call{"append", child.id, std::to_string(parent.id)});
}

void NullDom::insert_before(Node parent, Node child, Node ref) {
  std::map<uint64_t, Impl::FakeNode>::iterator p = impl_->nodes.find(parent.id);
  if (p != impl_->nodes.end()) {
    std::vector<uint64_t>& v = p->second.children;
    std::vector<uint64_t>::iterator it = std::find(v.begin(), v.end(), ref.id);
    if (it != v.end()) {
      v.insert(it, child.id);
    } else {
      v.push_back(child.id);
    }
  }
  std::map<uint64_t, Impl::FakeNode>::iterator c = impl_->nodes.find(child.id);
  if (c != impl_->nodes.end()) c->second.parent = parent.id;
  calls_.push_back(Call{"insert_before", child.id,
                        std::to_string(parent.id) + "<" + std::to_string(ref.id)});
}

void NullDom::remove(Node node) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) {
    std::map<uint64_t, Impl::FakeNode>::iterator p = impl_->nodes.find(it->second.parent);
    if (p != impl_->nodes.end()) {
      std::vector<uint64_t>& v = p->second.children;
      v.erase(std::remove(v.begin(), v.end(), node.id), v.end());
    }
  }
  calls_.push_back(Call{"remove", node.id, ""});
}

void NullDom::clear(Node parent) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(parent.id);
  if (it != impl_->nodes.end()) {
    it->second.children.clear();
    it->second.html.clear();
  }
  calls_.push_back(Call{"clear", parent.id, ""});
}

void NullDom::set_text(Node node, const std::string& text) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) {
    it->second.text = text;
    it->second.html.clear();  // textContent replaces any earlier innerHTML
  }
  calls_.push_back(Call{"set_text", node.id, text});
}

void NullDom::set_html(Node node, const std::string& html) {
  // No parser here: the markup is kept as the node's html and printed verbatim in
  // dump(), so tests can search for token classes ("hl-kw"). That is all they
  // need - the browser is the only backend that has to actually parse it.
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) it->second.html = html;
  calls_.push_back(Call{"set_html", node.id, html});
}

void NullDom::set_attr(Node node, const std::string& key, const std::string& value) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) Impl::set_attr_f(it->second, key, value);
  calls_.push_back(Call{"set_attr", node.id, key + "=" + value});
}

void NullDom::remove_attr(Node node, const std::string& key) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) {
    std::vector<std::pair<std::string, std::string> >& v = it->second.attrs;
    for (std::vector<std::pair<std::string, std::string> >::iterator i = v.begin();
         i != v.end();) {
      if (i->first == key) {
        i = v.erase(i);
      } else {
        ++i;
      }
    }
  }
  calls_.push_back(Call{"remove_attr", node.id, key});
}

void NullDom::set_style(Node node, const std::string& key, const std::string& value) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) Impl::set_attr_f(it->second, "style:" + key, value);
  calls_.push_back(Call{"set_style", node.id, key + "=" + value});
}

void NullDom::set_visible(Node node, bool visible) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) it->second.visible = visible;
  calls_.push_back(Call{"set_visible", node.id, visible ? "1" : "0"});
}

std::string NullDom::get_value(Node node) {
  std::map<uint64_t, Impl::FakeNode>::iterator it = impl_->nodes.find(node.id);
  if (it != impl_->nodes.end()) {
    for (size_t i = 0; i < it->second.attrs.size(); ++i) {
      if (it->second.attrs[i].first == "value") return it->second.attrs[i].second;
    }
    return it->second.text;
  }
  return "";
}

bool NullDom::is_focused(Node node) { return node.id == focused_for_test_; }

void NullDom::on(Node node, EventKind kind, int handler_id) {
  calls_.push_back(Call{"on", node.id,
                        std::string(event_kind_name(kind)) + "#" +
                            std::to_string(handler_id)});
}

void NullDom::off(Node node, EventKind kind) {
  calls_.push_back(Call{"off", node.id, event_kind_name(kind)});
}

void NullDom::bind_splitter(Node splitter, Node side,
                            std::function<void(int)> on_resize) {
  split_cb_ = on_resize;
  calls_.push_back(Call{"bind_splitter", splitter.id, std::to_string(side.id)});
}

void NullDom::bind_nav_splitter(Node splitter, Node nav,
                                std::function<void(int)> on_resize) {
  nav_split_cb_ = on_resize;
  calls_.push_back(Call{"bind_nav_splitter", splitter.id, std::to_string(nav.id)});
}

void NullDom::bind_tab_drag(Node strip, std::function<void(const std::string&)> cb) {
  tab_drag_cb_ = cb;
  calls_.push_back(Call{"bind_tab_drag", strip.id, ""});
}

void NullDom::place_popup(Node popup, Node anchor) {
  calls_.push_back(Call{"place_popup", popup.id, std::to_string(anchor.id)});
}

void NullDom::bind_outside_click(Node popup, std::function<void()> cb) {
  outside_cb_ = cb;
  calls_.push_back(Call{"bind_outside_click", popup.id, ""});
}

void NullDom::schedule(int ms, std::function<void()> cb) {
  // No timers in a test: queue the callback so run_scheduled_for_test can fire
  // it, which keeps "the leaving node is eventually removed" observable without
  // a real clock.
  (void)ms;
  scheduled_.push_back(std::move(cb));
  calls_.push_back(Call{"schedule", 0, ""});
}

void NullDom::bind_vsplitter(Node splitter, Node panel,
                             std::function<void(int)> on_resize) {
  vsplit_cb_ = on_resize;
  calls_.push_back(Call{"bind_vsplitter", splitter.id, std::to_string(panel.id)});
}

void NullDom::bind_drop_zone(
    Node node, std::function<void(const std::string&, const std::string&)> cb) {
  drop_cb_ = cb;
  calls_.push_back(Call{"bind_drop_zone", node.id, ""});
}

void NullDom::bind_global_key(std::function<void(const std::string&)> cb) {
  key_cb_ = cb;
  calls_.push_back(Call{"bind_global_key", 0, ""});
}

void NullDom::bind_key_input(Node node, std::function<void(const KeyInput&)> cb) {
  key_input_cb_ = cb;
  calls_.push_back(Call{"bind_key_input", node.id, ""});
}

void NullDom::focus(Node node) {
  calls_.push_back(Call{"focus", node.id, ""});
}

void NullDom::bind_cell_size(Node node, std::function<void(int, int)> cb) {
  cell_size_cb_ = cb;
  calls_.push_back(Call{"bind_cell_size", node.id, ""});
}

void NullDom::bind_file_picker(Node node, const std::string& pid,
                               std::function<void(const std::string&)> cb) {
  file_pick_cb_ = cb;
  calls_.push_back(Call{"bind_file_picker", node.id, pid});
}

void NullDom::bind_scroll_pin(Node node, std::function<void(bool)> cb) {
  scroll_pin_cb_ = cb;
  calls_.push_back(Call{"bind_scroll_pin", node.id, ""});
}

void NullDom::scroll_to_bottom(Node node) {
  calls_.push_back(Call{"scroll_to_bottom", node.id, ""});
}

void NullDom::bind_scroll_edges(Node node,
                                std::function<void(bool, bool)> cb) {
  scroll_edges_cb_ = cb;
  calls_.push_back(Call{"bind_scroll_edges", node.id, ""});
}

int NullDom::scroll_top(Node node) {
  std::map<uint64_t, int>::const_iterator it = scroll_tops_.find(node.id);
  return it == scroll_tops_.end() ? 0 : it->second;
}

void NullDom::set_scroll_top(Node node, int top) {
  scroll_tops_[node.id] = top;
  calls_.push_back(Call{"set_scroll_top", node.id, std::to_string(top)});
}

// No layout here, so these report the geometry the app has "measured": tests set
// it through set_scroll_geometry_for_test when they need a non-zero container.
int NullDom::scroll_height(Node node) {
  std::map<uint64_t, int>::const_iterator it = scroll_heights_.find(node.id);
  return it == scroll_heights_.end() ? 0 : it->second;
}

int NullDom::client_height(Node node) {
  std::map<uint64_t, int>::const_iterator it = client_heights_.find(node.id);
  return it == client_heights_.end() ? 0 : it->second;
}

void NullDom::copy_text(const std::string& text) {
  last_copied_ = text;
  calls_.push_back(Call{"copy_text", 0, text});
}

void NullDom::play_animation(Node node, const std::string& cls) {
  if (cls.empty()) return;
  played_anims_.push_back(cls);
  calls_.push_back(Call{"play_animation", node.id, cls});
}

void NullDom::set_appearance(const Appearance& a) {
  appearance_ = a;
  calls_.push_back(Call{"set_appearance", 0,
                        "palette=" + a.palette + " mode=" + a.mode +
                            " font=" + a.font + " mono=" + a.mono +
                            " size=" + std::to_string(a.font_size) +
                            " tabs=" + a.tabs + " style=" + a.style +
                            " accent=" + a.accent});
}

void NullDom::set_user_css(const std::string& css) {
  user_css_ = css;
  calls_.push_back(Call{"set_user_css", 0, "bytes=" + std::to_string(css.size())});
}

std::string NullDom::dump() const {
  std::ostringstream os;
  impl_->dump_rec(os, 1, 0);
  return os.str();
}

int NullDom::count_of(const std::string& method) const {
  int n = 0;
  for (size_t i = 0; i < calls_.size(); ++i) {
    if (calls_[i].method == method) ++n;
  }
  return n;
}

}  // namespace ui
}  // namespace fs
