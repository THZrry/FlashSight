// folder_picker.cpp - Windows folder dialog + folder search helpers.
#include "folder_picker.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <ghc/filesystem.hpp>

namespace fs {

bool pick_folder_dialog(std::string* out) {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED |
                                           COINIT_DISABLE_OLE1DDE);
  bool com_owned = SUCCEEDED(hr);
  if (hr == RPC_E_CHANGED_MODE) com_owned = false;  // already STA/MTA: reuse

  bool ok = false;
  IFileDialog* dlg = nullptr;
  hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&dlg));
  if (SUCCEEDED(hr)) {
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
      dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM |
                      FOS_PATHMUSTEXIST);
    }
    hr = dlg->Show(nullptr);
    if (SUCCEEDED(hr)) {
      IShellItem* item = nullptr;
      if (SUCCEEDED(dlg->GetResult(&item))) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
          int len = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0,
                                        nullptr, nullptr);
          if (len > 0) {
            std::string buf(static_cast<size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, path, -1, &buf[0], len, nullptr,
                                nullptr);
            buf.resize(static_cast<size_t>(len - 1));  // drop the NUL
            if (out) *out = buf;
            ok = true;
          }
          CoTaskMemFree(path);
        }
        item->Release();
      }
    }
    dlg->Release();
  }
  if (com_owned) CoUninitialize();
  return ok;
}

bool pick_file_dialog(std::string* out, const std::string& filter_desc,
                      const std::string& filter_spec) {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED |
                                           COINIT_DISABLE_OLE1DDE);
  bool com_owned = SUCCEEDED(hr);
  if (hr == RPC_E_CHANGED_MODE) com_owned = false;

  bool ok = false;
  IFileDialog* dlg = nullptr;
  hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&dlg));
  if (SUCCEEDED(hr)) {
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
      // NOTE: no FOS_PICKFOLDERS - that flag is the only difference from the
      // folder dialog, and with it the same dialog picks files instead.
      dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST |
                      FOS_PATHMUSTEXIST);
    }
    if (!filter_spec.empty()) {
      // COMDLG_FILTERSPEC wants wide strings; convert from UTF-8.
      auto widen = [](const std::string& s) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
        if (!w.empty()) w.resize(w.size() - 1);
        return w;
      };
      std::wstring wd = widen(filter_desc.empty() ? "文件" : filter_desc);
      std::wstring ws = widen(filter_spec);
      COMDLG_FILTERSPEC spec[1];
      spec[0].pszName = wd.c_str();
      spec[0].pszSpec = ws.c_str();
      dlg->SetFileTypes(1, spec);
    }
    hr = dlg->Show(nullptr);
    if (SUCCEEDED(hr)) {
      IShellItem* item = nullptr;
      if (SUCCEEDED(dlg->GetResult(&item))) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
          int len = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0,
                                        nullptr, nullptr);
          if (len > 0) {
            std::string buf(static_cast<size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, path, -1, &buf[0], len, nullptr,
                                nullptr);
            buf.resize(static_cast<size_t>(len - 1));
            if (out) *out = buf;
            ok = true;
          }
          CoTaskMemFree(path);
        }
        item->Release();
      }
    }
    dlg->Release();
  }
  if (com_owned) CoUninitialize();
  return ok;
}

void set_portal_parent_provider(std::function<std::string()>) {}

bool reveal_in_file_manager(const std::string& path) {
  if (path.empty()) return false;
  // explorer has quirky exit codes; fire and forget
  std::string cmd = "explorer \"" + path + "\"";
  return std::system(cmd.c_str()) != -1;
}

// Launch a URL in the default browser. ShellExecute is used rather than `start`
// because it does not go through cmd.exe, so a URL containing '&' or '"' cannot
// turn into a command injection.
bool open_url_in_browser(const std::string& url) {
  if (url.empty()) return false;
  // Only http(s): a markdown link is model output, and "file://" or a custom
  // protocol would let it launch arbitrary local handlers.
  if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0) {
    return false;
  }
  HINSTANCE r = ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  return reinterpret_cast<intptr_t>(r) > 32;
}

bool open_path_with(const std::string& path, const std::string& app) {
  if (path.empty()) return false;
  if (app.empty()) {
    HINSTANCE r = ShellExecuteA(nullptr, "open", path.c_str(), nullptr, nullptr,
                                SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(r) > 32;
  }
  std::string cmd = "\"" + app + "\" \"" + path + "\"";
  return std::system(cmd.c_str()) != -1;
}

std::vector<std::string> default_search_roots() {
  std::vector<std::string> roots;
  char buf[MAX_PATH];
  // userprofile (C:\Users\X)
  if (GetEnvironmentVariableA("USERPROFILE", buf, MAX_PATH) > 0) {
    roots.push_back(buf);
  }
  // drive roots (C: through Z:)
  DWORD drives = GetLogicalDrives();
  for (int i = 0; i < 26; ++i) {
    if (drives & (1u << i)) {
      std::string root;
      root += static_cast<char>('A' + i);
      root += ":\\";
      UINT type = GetDriveTypeA(root.c_str());
      if (type == DRIVE_FIXED) roots.push_back(root);  // skip remotes/cdrom
    }
  }
  return roots;
}

namespace {

std::string lower_ascii(const std::string& s) {
  std::string o = s;
  std::transform(o.begin(), o.end(), o.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return o;
}

bool is_noise_dir(const std::string& name) {
  static const char* noise[] = {
      ".git", ".svn", ".hg", "node_modules", "windows", "program files",
      "program files (x86)", "appdata", "programdata", "system volume information",
      "$recycle.bin", ".cache", ".vscode", ".venv", "venv", "dist", "build",
  };
  std::string l = lower_ascii(name);
  for (size_t i = 0; i < sizeof(noise) / sizeof(noise[0]); ++i) {
    if (l == noise[i]) return true;
  }
  return false;
}

}  // namespace

std::string find_folder_by_name(const std::vector<std::string>& roots,
                                const std::string& name, int depth) {
  if (name.empty() || depth < 0) return "";
  std::string want = lower_ascii(name);
  std::vector<std::pair<std::string, int> > level;
  for (size_t i = 0; i < roots.size(); ++i) {
    level.push_back(std::make_pair(roots[i], 0));
  }
  // BFS over roots in parallel so shallow hits beat deep ones globally
  while (!level.empty()) {
    std::vector<std::pair<std::string, int> > next;
    for (size_t i = 0; i < level.size(); ++i) {
      const std::string& dir = level[i].first;
      int d = level[i].second;
      std::error_code ec;
      ghc::filesystem::directory_iterator it(dir, ec), end;
      if (ec) continue;
      for (; it != end; it.increment(ec)) {
        if (ec) break;
        ghc::filesystem::path p = it->path();
        std::string fname = p.filename().string();
        bool is_dir = ghc::filesystem::is_directory(p, ec);
        if (!is_dir) continue;
        if (lower_ascii(fname) == want) return p.string();
        if (d + 1 <= depth && !is_noise_dir(fname)) {
          next.push_back(std::make_pair(p.string(), d + 1));
        }
      }
    }
    level.swap(next);
  }
  return "";
}

}  // namespace fs

#else  // not Windows

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#include <ghc/filesystem.hpp>

#if defined(__linux__)
// The Linux folder picker must run on the user's session: the WebView is GTK4
// but the Web server is headless, so neither can be assumed to have GTK on the
// calling thread. xdg-desktop-portal is the common ground: its FileChooser is
// implemented by the desktop's own file manager (strata here) and GDBus only
// needs the session bus, not a display connection.
#include <gio/gio.h>
#endif

namespace fs {

namespace {
std::function<std::string()>& portal_parent_provider() {
  static std::function<std::string()> p;
  return p;
}
}  // namespace

void set_portal_parent_provider(std::function<std::string()> provider) {
  portal_parent_provider() = std::move(provider);
}

std::string lower_ascii(const std::string& s) {
  std::string o = s;
  std::transform(o.begin(), o.end(), o.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return o;
}

bool is_noise_dir(const std::string& name) {
  static const char* noise[] = {
      ".git", ".svn", ".hg", "node_modules", "build", "dist", ".cache",
      ".local", ".config", ".npm", ".cargo", ".rustup", "target", ".venv",
      "venv", "__pycache__", ".idea", ".vscode", "snap", "go", ".gradle",
  };
  std::string l = lower_ascii(name);
  for (size_t i = 0; i < sizeof(noise) / sizeof(noise[0]); ++i) {
    if (l == noise[i]) return true;
  }
  return false;
}

#if defined(__linux__)

namespace {

// The portal answers asynchronously on the Request object returned by OpenFile.
struct PortalPick {
  GMainLoop* loop = nullptr;
  bool done = false;
  bool timeout_fired = false;
  bool ok = false;
  std::string path;
};

void portal_response(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                     const gchar*, GVariant* params, gpointer user_data) {
  PortalPick* p = static_cast<PortalPick*>(user_data);
  if (p->done) return;
  guint response = 2;
  GVariant* results = nullptr;
  g_variant_get(params, "(u@a{sv})", &response, &results);
  if (std::getenv("FS_PORTAL_DEBUG")) {
    std::fprintf(stderr, "[portal] response=%u\n", response);
    std::fflush(stderr);
  }
  if (response == 0 && results) {
    GVariant* uris = g_variant_lookup_value(results, "uris",
                                            G_VARIANT_TYPE_STRING_ARRAY);
    if (uris) {
      gsize n = 0;
      gchar** arr = g_variant_dup_strv(uris, &n);
      if (n > 0 && arr[0]) {
        GFile* f = g_file_new_for_uri(arr[0]);
        if (f) {
          char* path = g_file_get_path(f);
          if (path) {
            p->path = path;
            p->ok = true;
            g_free(path);
          }
          g_object_unref(f);
        }
      }
      g_strfreev(arr);
      g_variant_unref(uris);
    }
  }
  if (results) g_variant_unref(results);
  p->done = true;
  if (p->loop) g_main_loop_quit(p->loop);
}

gboolean portal_timeout(gpointer data) {
  PortalPick* p = static_cast<PortalPick*>(data);
  p->done = true;
  p->timeout_fired = true;
  if (p->loop) g_main_loop_quit(p->loop);
  return G_SOURCE_REMOVE;
}

std::string sanitize_sender(const char* unique) {
  std::string s = unique ? unique : "";
  if (!s.empty() && s[0] == ':') s.erase(0, 1);
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '.') s[i] = '_';
  }
  return s;
}

}  // namespace

bool portal_pick(bool directory, const char* title, std::string* out) {
  // A private thread-default context: the caller may be a backend worker or the
  // GTK main thread, and the portal response must be dispatched where the
  // subscription was made.
  GMainContext* mctx = g_main_context_new();
  g_main_context_push_thread_default(mctx);
  GError* err = nullptr;
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!bus) {
    if (err) g_error_free(err);
    g_main_context_pop_thread_default(mctx);
    g_main_context_unref(mctx);
    return false;
  }

  static guint seq = 0;
  char token[80];
  g_snprintf(token, sizeof token, "flashsight_folder_%u_%u",
             static_cast<unsigned>(getpid()), ++seq);
  // Predicted request path (the portal constructs it from the caller's unique
  // name and handle_token). Subscribing before OpenFile avoids losing an
  // immediate Response.
  std::string request_path =
      "/org/freedesktop/portal/desktop/request/" +
      sanitize_sender(g_dbus_connection_get_unique_name(bus)) + "/" + token;

  PortalPick p;
  p.loop = g_main_loop_new(mctx, FALSE);
  guint sub_pred = g_dbus_connection_signal_subscribe(
      bus, "org.freedesktop.portal.Desktop",
      "org.freedesktop.portal.Request", "Response", request_path.c_str(),
      nullptr, G_DBUS_SIGNAL_FLAGS_NONE, portal_response, &p, nullptr);

  std::string parent;
  if (portal_parent_provider()) parent = portal_parent_provider()();
  if (std::getenv("FS_PORTAL_DEBUG")) {
    std::fprintf(stderr, "[portal] parent='%s' directory=%d\n",
                 parent.c_str(), directory ? 1 : 0);
    std::fflush(stderr);
  }

  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&opts, "{sv}", "handle_token",
                        g_variant_new_string(token));
  g_variant_builder_add(&opts, "{sv}", "directory",
                        g_variant_new_boolean(directory));
  g_variant_builder_add(&opts, "{sv}", "multiple",
                        g_variant_new_boolean(FALSE));
  g_variant_builder_add(&opts, "{sv}", "modal",
                        g_variant_new_boolean(TRUE));

  GVariant* ret = g_dbus_connection_call_sync(
      bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.FileChooser", "OpenFile",
      g_variant_new("(ssa{sv})", parent.c_str(),
                    title ? title : "选择文件", &opts),
      G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 30000, nullptr, &err);
  bool call_ok = ret != nullptr;
  std::string returned;
  guint sub_ret = 0;
  if (ret) {
    const gchar* handle = nullptr;
    g_variant_get(ret, "(&o)", &handle);
    if (handle) returned = handle;
    g_variant_unref(ret);
    if (!returned.empty() && returned != request_path) {
      sub_ret = g_dbus_connection_signal_subscribe(
          bus, "org.freedesktop.portal.Desktop",
          "org.freedesktop.portal.Request", "Response", returned.c_str(),
          nullptr, G_DBUS_SIGNAL_FLAGS_NONE, portal_response, &p, nullptr);
    }
  } else if (err) {
    g_error_free(err);
  }

  if (call_ok) {
    guint timeout = g_timeout_add_seconds(600, portal_timeout, &p);
    g_main_loop_run(p.loop);
    if (!p.timeout_fired) g_source_remove(timeout);
  }
  g_dbus_connection_signal_unsubscribe(bus, sub_pred);
  if (sub_ret) g_dbus_connection_signal_unsubscribe(bus, sub_ret);
  g_main_loop_unref(p.loop);
  g_object_unref(bus);
  g_main_context_pop_thread_default(mctx);
  g_main_context_unref(mctx);
  if (p.ok && out) *out = p.path;
  return p.ok;
}

bool pick_folder_dialog(std::string* out) {
  return portal_pick(true, "选择文件夹", out);
}

bool pick_file_dialog(std::string* out, const std::string& filter_desc,
                      const std::string&) {
  return portal_pick(false,
                     filter_desc.empty() ? "选择文件" : filter_desc.c_str(), out);
}

#else  // !__linux__

bool pick_folder_dialog(std::string*) { return false; }

bool pick_file_dialog(std::string*, const std::string&, const std::string&) {
  return false;
}

#endif

bool reveal_in_file_manager(const std::string& path) {
  if (path.empty()) return false;
  return std::system(("xdg-open \"" + path + "\" >/dev/null 2>&1 &").c_str()) != -1;
}

bool open_url_in_browser(const std::string& url) {
  if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0) {
    return false;
  }
  return std::system(("xdg-open \"" + url + "\" >/dev/null 2>&1 &").c_str()) != -1;
}

bool open_path_with(const std::string& path, const std::string& app) {
  if (path.empty()) return false;
  std::string cmd = app.empty() ? ("xdg-open \"" + path + "\"")
                                : ("\"" + app + "\" \"" + path + "\"");
  return std::system((cmd + " >/dev/null 2>&1 &").c_str()) != -1;
}

std::vector<std::string> default_search_roots() {
  std::vector<std::string> roots;
  const char* home = std::getenv("HOME");
  if (!home || !*home) return roots;
  roots.push_back(home);
  const char* subs[] = {"Desktop", "Documents", "Downloads", "Projects",
                        "projects", "src", "code"};
  for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); ++i) {
    std::string p = std::string(home) + "/" + subs[i];
    std::error_code ec;
    if (ghc::filesystem::is_directory(p, ec) && !ec) roots.push_back(p);
  }
  return roots;
}

std::string find_folder_by_name(const std::vector<std::string>& roots,
                                const std::string& name, int depth) {
  if (name.empty() || depth < 0) return "";
  const std::string want = lower_ascii(name);
  std::vector<std::pair<std::string, int> > level;
  for (size_t i = 0; i < roots.size(); ++i) {
    std::error_code ec;
    if (ghc::filesystem::is_directory(roots[i], ec) && !ec) {
      level.push_back(std::make_pair(roots[i], 0));
    }
  }
  size_t visited = 0;
  // BFS so shallow hits beat deep ones. The cap matters: a browser drop only
  // carries the folder NAME, and scanning a whole home directory without a
  // bound would freeze the backend.
  while (!level.empty() && visited < 20000) {
    std::vector<std::pair<std::string, int> > next;
    for (size_t i = 0; i < level.size(); ++i) {
      const std::string& dir = level[i].first;
      int d = level[i].second;
      std::error_code ec;
      ghc::filesystem::directory_iterator it(dir, ec), end;
      if (ec) continue;
      for (; it != end; it.increment(ec)) {
        if (ec) break;
        if (++visited >= 20000) break;
        ghc::filesystem::path p = it->path();
        std::string fname = p.filename().string();
        std::error_code ec2;
        if (!ghc::filesystem::is_directory(p, ec2) || ec2) continue;
        if (lower_ascii(fname) == want) return p.string();
        if (d < depth && !is_noise_dir(fname)) {
          next.push_back(std::make_pair(p.string(), d + 1));
        }
      }
      if (visited >= 20000) break;
    }
    level.swap(next);
  }
  return "";
}

}  // namespace fs

#endif
