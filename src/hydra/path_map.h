/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* Asset paths for mixed farms (USD Nodes plan 38 > E): one job renders on Windows and Linux machines whose project
 * folders differ (X:/proj on one, /mnt/proj on the other). A path map rewrites the start of a path; `${NAME}` takes an
 * environment variable's value. Header-only: cycles_usd_render reads the maps it is given, the resolver
 * (path_map_resolver.cpp, a plugin of its own) applies them to every asset path inside the USD files. */

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace ccl::path_map {

/* The environment variable that carries the maps from the program to the resolver: lines of `from=to`. */
inline constexpr const char *ENV = "CYCLES_USD_PATH_MAP";

using Map = std::vector<std::pair<std::string, std::string>>;

inline std::string slashes(std::string path)
{
  std::replace(path.begin(), path.end(), '\\', '/');
  return path;
}

inline bool same_letter(const char a, const char b)
{
  return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
}

/* `path` with its longest matching `from` replaced by its `to`; unchanged when none matches. A `from` matches a whole
 * folder (`X:/proj` matches `X:/proj/a.usd`, not `X:/project`), with either slash and in any letter case (Windows
 * paths: a job's paths are typed by people and written by several programs). */
inline std::string apply(const Map &map, const std::string &path)
{
  const std::string normal = slashes(path);
  const std::pair<std::string, std::string> *best = nullptr;
  size_t best_length = 0;
  for (const auto &entry : map) {
    std::string from = slashes(entry.first);
    while (from.size() > 1 && from.back() == '/') {
      from.pop_back();
    }
    if (from.empty() || from.size() > normal.size() || from.size() <= best_length) {
      continue;
    }
    if (!std::equal(from.begin(), from.end(), normal.begin(), same_letter)) {
      continue;
    }
    if (normal.size() > from.size() && normal[from.size()] != '/' && from.back() != '/') {
      continue;
    }
    best = &entry;
    best_length = from.size();
  }
  if (best == nullptr) {
    return path;
  }
  std::string to = slashes(best->second);
  while (to.size() > 1 && to.back() == '/') {
    to.pop_back();
  }
  return to + normal.substr(best_length);
}

/* `${NAME}` replaced by the variable's value; an unset variable stays as written (the resolver then fails on that path,
 * which names it). */
inline std::string expand(const std::string &path)
{
  std::string out;
  size_t at = 0;
  while (true) {
    const size_t open = path.find("${", at);
    const size_t close = open == std::string::npos ? std::string::npos : path.find('}', open + 2);
    if (close == std::string::npos) {
      out += path.substr(at);
      return out;
    }
    const std::string name = path.substr(open + 2, close - open - 2);
    const char *value = name.empty() ? nullptr : std::getenv(name.c_str());
    out += path.substr(at, open - at);
    out += value ? std::string(value) : path.substr(open, close - open + 1);
    at = close + 1;
  }
}

/* `from=to` lines (the environment variable's form, and --path-map's). The last `=` splits: Windows paths hold `:`,
 * never `=`. */
inline Map parse(const std::string &text)
{
  Map map;
  size_t at = 0;
  while (at <= text.size()) {
    size_t end = text.find('\n', at);
    if (end == std::string::npos) {
      end = text.size();
    }
    std::string line = text.substr(at, end - at);
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const size_t split = line.rfind('=');
    if (split != std::string::npos && split > 0) {
      map.emplace_back(line.substr(0, split), line.substr(split + 1));
    }
    at = end + 1;
  }
  return map;
}

inline std::string format(const Map &map)
{
  std::string text;
  for (const auto &[from, to] : map) {
    text += from + "=" + to + "\n";
  }
  return text;
}

}  // namespace ccl::path_map
