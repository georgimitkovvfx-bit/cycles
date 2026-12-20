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
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace ccl::path_map {

/* The environment variable that carries the maps from the program to the resolver: lines of `from=to` (people's form)
 * or `from<tab>to` (the program's, format()). */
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

/* One line as `from` and `to`; false when it is none. A tab splits first: format() writes the program's maps that way,
 * so a path holding `=` (--path-map-file) reaches the resolver as it was given. Else an `=`; with several (either
 * folder may hold one) the first whose `to` exists here — a render machine has its own folder, not the other
 * machine's (a mixed farm maps both ways) — else the first, as in NAME=VALUE. */
inline bool split(const std::string &line, std::string &from, std::string &to)
{
  size_t at = line.find('\t');
  if (at == std::string::npos) {
    at = line.find('=', 1);
    if (at != std::string::npos && line.find('=', at + 1) != std::string::npos) {
      for (size_t next = at; next != std::string::npos; next = line.find('=', next + 1)) {
        std::error_code error;
        if (std::filesystem::exists(std::filesystem::path(line.substr(next + 1)), error)) {
          at = next;
          break;
        }
      }
    }
  }
  if (at == std::string::npos || at == 0) {
    return false;
  }
  from = line.substr(0, at);
  to = line.substr(at + 1);
  return true;
}

/* Lines of split()'s forms (the environment variable, --path-map). */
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
    std::string from, to;
    if (split(line, from, to)) {
      map.emplace_back(std::move(from), std::move(to));
    }
    at = end + 1;
  }
  return map;
}

inline std::string format(const Map &map)
{
  std::string text;
  for (const auto &[from, to] : map) {
    text += from + "\t" + to + "\n";
  }
  return text;
}

}  // namespace ccl::path_map
