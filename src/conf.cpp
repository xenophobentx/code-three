// hp.conf beside the DLL: "key = value" lines, '#' starts a comment. Keys are case-insensitive.
// An environment variable HP_<KEY> (upper case) wins over the file (test aid).
#include <windows.h>
#include <cctype>
#include <cstdlib>
#include <map>
#include <string>
#include "common.h"

static std::map<std::string, std::string> g_conf;
static bool g_present = false;

static std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && isspace((unsigned char)s[a])) ++a;
  while (b > a && isspace((unsigned char)s[b - 1])) --b;
  return s.substr(a, b - a);
}

static std::string lower(std::string s) {
  for (char& c : s) c = (char)tolower((unsigned char)c);
  return s;
}

void hp_conf_load() {
  std::wstring p = hp_dir() + L"hp.conf";
  HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  std::string text;
  char buf[4096];
  DWORD got;
  while (ReadFile(f, buf, sizeof buf, &got, nullptr) && got) text.append(buf, got);
  CloseHandle(f);
  g_present = true;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t e = text.find('\n', pos);
    if (e == std::string::npos) e = text.size();
    std::string line = text.substr(pos, e - pos);
    pos = e + 1;
    size_t h = line.find('#');
    if (h != std::string::npos) line.erase(h);
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = lower(trim(line.substr(0, eq))), v = trim(line.substr(eq + 1));
    if (!k.empty()) g_conf[k] = v;
  }
}

bool hp_conf_present() { return g_present; }

// The settings menu: the key's value in memory and in hp.conf. The file is rewritten in place: the key's line is
// replaced (or appended), comments and every other line stay. Written to hp.conf.new first, then moved over.
bool hp_conf_set(const char* key, const std::string& value) {
  const std::string k = lower(key);
  g_conf[k] = value;
  std::wstring p = hp_dir() + L"hp.conf", tmp = p + L".new";
  std::string text;
  HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    char buf[4096];
    DWORD got;
    while (ReadFile(f, buf, sizeof buf, &got, nullptr) && got) text.append(buf, got);
    CloseHandle(f);
  }
  const std::string nl = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  const std::string line = k + " = " + value;
  std::string out;
  bool done = false;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t e = text.find('\n', pos);
    size_t next = e == std::string::npos ? text.size() : e + 1;
    std::string l = text.substr(pos, next - pos);
    std::string body = l;
    size_t h = body.find('#');
    if (h != std::string::npos) body.erase(h);
    size_t eq = body.find('=');
    if (eq != std::string::npos && lower(trim(body.substr(0, eq))) == k) {
      if (!done) out += line + nl;  // later duplicates of the key are dropped
      done = true;
    } else {
      out += l;
    }
    pos = next;
  }
  if (!done) {
    if (!out.empty() && out.back() != '\n') out += nl;
    out += line + nl;
  }
  HANDLE w = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (w == INVALID_HANDLE_VALUE) {
    hp_log("[conf] %s = %s: hp.conf.new could not be made (%lu)", k.c_str(), value.c_str(), GetLastError());
    return false;
  }
  DWORD wrote = 0;
  BOOL ok = WriteFile(w, out.data(), (DWORD)out.size(), &wrote, nullptr) && wrote == out.size();
  CloseHandle(w);
  if (!ok || !MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp.c_str());
    hp_log("[conf] %s = %s: hp.conf could not be written (%lu)", k.c_str(), value.c_str(), GetLastError());
    return false;
  }
  g_present = true;
  hp_log("[conf] %s = %s saved", k.c_str(), value.c_str());
  return true;
}

std::string hp_conf(const char* key) {
  std::string env = "HP_";
  for (const char* c = key; *c; ++c) env += (char)toupper((unsigned char)*c);
  if (const char* e = getenv(env.c_str())) return e;
  auto it = g_conf.find(lower(key));
  return it == g_conf.end() ? std::string() : it->second;
}

bool hp_conf_bool(const char* key, bool def) {
  std::string v = lower(hp_conf(key));
  if (v == "true" || v == "1" || v == "on" || v == "yes") return true;
  if (v == "false" || v == "0" || v == "off" || v == "no") return false;
  return def;
}

int hp_conf_int(const char* key, int def) {
  std::string v = hp_conf(key);
  if (v.empty()) return def;
  char* end;
  long n = strtol(v.c_str(), &end, 0);
  return *end ? def : (int)n;
}
