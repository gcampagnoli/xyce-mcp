// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "netlist.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace xymcp {
namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// A word of a netlist line and whether it names a file for certain (file=X, .include X).
struct Token {
    std::string text;
    bool file = false;
};

// Splits on what may come before a file name: blanks, quotes, '=', '(', '{' and ','.
std::vector<Token> tokens(const std::string& line) {
    std::vector<Token> out;
    std::string cur, key;
    bool file_next = false;
    auto flush = [&]() {
        if (cur.empty()) return;
        out.push_back(Token{cur, file_next});
        key = lower(cur);
        file_next = false;
        cur.clear();
    };
    for (char c : line) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == '"' || c == '\'' || c == '(' || c == '{' || c == ',') {
            flush();
        } else if (c == '=') {
            flush();
            file_next = key == "file";
        } else {
            cur += c;
        }
    }
    flush();
    return out;
}

bool has_parent_component(const std::string& t) {
    for (const auto& part : fs::path(t))
        if (part == "..") return true;
    return false;
}

std::string check(const std::string& text, const PathPolicy& policy, const fs::path& base, NetlistInfo& info,
                  bool has_title, std::set<fs::path>& seen) {
    std::istringstream is(text);
    std::string line;
    int lineno = 0;
    while (std::getline(is, line)) {
        ++lineno;
        if (lineno == 1 && has_title) continue;
        const std::string body = trim(line);
        if (body.empty() || body[0] == '*') continue;
        auto ws = tokens(body);
        if (ws.empty()) continue;
        const std::string w = lower(ws[0].text);
        const std::string where = "line " + std::to_string(lineno) + ": ";

        if (w == ".print") {
            info.has_print = true;
            if (ws.size() > 1 && lower(ws[1].text) == "noise") info.has_noise_print = true;
        }
        if (w == ".noise") info.has_noise = true;

        const bool include = w == ".include" || w == ".inc" || w == ".incl" || w == ".lib";
        if (include && ws.size() > 1) ws[1].file = true;

        for (const auto& tok : ws) {
            const std::string& t = tok.text;
            // A lone "/" or "//" is an operator, not the root directory.
            if (t.find_first_not_of('/') == std::string::npos) continue;
            const fs::path p = t[0] == '/' ? fs::path(t) : base / t;
            std::error_code ec;
            const bool exists = fs::exists(p, ec);
            bool is_path = tok.file || has_parent_component(t) || exists || (t[0] == '~' && t.size() > 1);
            // "/name/..." is a path; "/2" after a parenthesis is a division.
            if (t[0] == '/') is_path = is_path || t.find('/', 1) != std::string::npos;
            if (!is_path) continue;
            if (!policy.unsafe) {
                if (t[0] == '~') return where + "home directory paths are not allowed: " + t;
                bool ok = path_within(p, base);
                for (const auto& d : policy.allowed_dirs) ok = ok || path_within(p, d);
                if (!ok)
                    return where + "the path '" + t +
                           "' is outside the working directory and the allowed directories";
            }
        }

        // Included netlists are checked (and scanned for .print) too. ".lib NAME" opens a
        // section of a library file: there is no file of that name.
        if (include && ws.size() > 1) {
            const std::string& t = ws[1].text;
            const fs::path p = t[0] == '/' ? fs::path(t) : base / t;
            std::error_code ec;
            const fs::path canon = fs::weakly_canonical(p, ec);
            if (ec || !fs::is_regular_file(canon, ec) || !seen.insert(canon).second) continue;
            std::ifstream f(canon, std::ios::binary);
            std::ostringstream ss;
            ss << f.rdbuf();
            const std::string why = check(ss.str(), policy, base, info, false, seen);
            if (!why.empty()) return t + ": " + why;
        }
    }
    return {};
}

} // namespace

bool path_within(const fs::path& path, const fs::path& dir) {
    std::error_code ec;
    const fs::path p = fs::weakly_canonical(path, ec);
    if (ec) return false;
    auto pi = p.begin();
    for (auto di = dir.begin(); di != dir.end(); ++di, ++pi) {
        if (di->empty()) continue; // trailing separator
        if (pi == p.end() || *pi != *di) return false;
    }
    return true;
}

std::string check_netlist(const std::string& text, const PathPolicy& policy, const fs::path& base_dir,
                          NetlistInfo& info, bool has_title) {
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(base_dir, ec);
    std::set<fs::path> seen;
    return check(text, policy, base, info, has_title, seen);
}

std::string add_line(const std::string& text, const std::string& added) {
    std::istringstream is(text);
    std::string line, out;
    bool done = false;
    while (std::getline(is, line)) {
        if (!done && lower(trim(line)) == ".end") {
            out += added + "\n";
            done = true;
        }
        out += line + "\n";
    }
    if (!done) out += added + "\n";
    return out;
}

LogSummary summarize_log(const std::string& log) {
    LogSummary s;
    std::istringstream is(log);
    std::string line;
    std::vector<std::string>* current = nullptr; // message being continued
    std::set<std::string> seen;
    std::string message;
    auto flush = [&]() {
        if (current && current->size() < 50 && seen.insert(message).second) current->push_back(message);
        current = nullptr;
    };
    while (std::getline(is, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string l = lower(line);
        const bool continuation = current && !line.empty() && line[0] == ' ';
        if (continuation) {
            message += " " + trim(line);
            continue;
        }
        flush();
        // Statistics lines such as "Number Failed Linear Solves" are not messages.
        const bool error = l.find("error in") != std::string::npos || l.find("error:") != std::string::npos ||
                           l.find("fatal") == 0 || l.find("netlist fatal") != std::string::npos ||
                           l.find("time step too small") != std::string::npos ||
                           l.find("simulation aborted") != std::string::npos;
        const bool warning = l.find("warning") != std::string::npos;
        if (error || warning) {
            current = error ? &s.errors : &s.warnings;
            message = trim(line);
        }
    }
    flush();
    return s;
}

} // namespace xymcp
