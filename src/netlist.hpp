// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace xymcp {

// What a netlist may reach on the host. Netlists come from MCP clients, possibly remote
// ones through mcp-proxy-server, and Xyce reads and writes the files they name (.include,
// .lib, PWL FILE, tablefile(), .print file=, ...): unless unsafe is set, check_netlist
// refuses the paths (absolute, ~, or with a .. component) that resolve outside the
// netlist's own directory and the allowed directories, also inside included netlists.
// It is a filter, not a sandbox: run the server under an unprivileged account.
struct PathPolicy {
    bool unsafe = false;
    std::vector<std::filesystem::path> allowed_dirs; // canonical
};

// What the server needs to know about a netlist before running it.
struct NetlistInfo {
    bool has_print = false;       // any .print line: results come from its tables
    bool has_noise = false;       // .noise analysis
    bool has_noise_print = false; // .print noise
};

// Returns an empty string when the netlist is acceptable, the reason otherwise, and fills
// info (also when unsafe). base_dir: the directory relative paths resolve against (where
// Xyce runs). has_title: the first line is the title (not for included files).
std::string check_netlist(const std::string& text,
                          const PathPolicy& policy,
                          const std::filesystem::path& base_dir,
                          NetlistInfo& info,
                          bool has_title = true);

// The netlist with line added before .end (at the end when there is none).
std::string add_line(const std::string& text, const std::string& line);

// True if path (made canonical) lies inside dir (already canonical).
bool path_within(const std::filesystem::path& path, const std::filesystem::path& dir);

struct LogSummary {
    std::vector<std::string> errors;   // messages, continuation lines joined
    std::vector<std::string> warnings;
};

LogSummary summarize_log(const std::string& log);

} // namespace xymcp
