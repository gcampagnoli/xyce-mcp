// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "netlist.hpp"

namespace xymcp {

using json = nlohmann::json;

struct Config {
    std::string xyce = "Xyce";                         // executable, looked up in PATH
    std::vector<std::filesystem::path> roots;          // where simulate_file finds netlists
    // mcp-proxy-server.json: its upload_dir (the shared folder of the proxy) is a root too,
    // read again at every call so that it follows changes of the proxy configuration.
    std::filesystem::path proxy_config;
    std::vector<std::filesystem::path> include_dirs;   // extra directories netlists may read
    bool unsafe = false;                               // skip the netlist checks
    std::string mpirun = "mpirun";                     // used when processes > 1
    std::string bind_to = "core";                      // mpirun --bind-to
    int default_processes = 1;                         // 1: Xyce alone, without mpirun
    int max_processes = 0;                             // 0: the physical cores of the host
    int default_timeout_s = 0;                         // 0: no timeout
    int max_timeout_s = 0;                             // 0: no limit
    int default_max_points = 500;
    int max_points_limit = 100000;
    std::size_t max_values = 400000;                   // numbers returned by one call
    std::size_t max_output = 16u << 20;                // Xyce output kept in memory
};

class Server {
public:
    explicit Server(Config cfg);

    // Handles one JSON-RPC message; returns the response, or nothing for notifications.
    std::optional<json> handle(const json& msg);

private:
    json tools() const;
    json call_tool(const std::string& name, const json& args);
    json tool_info();
    json tool_simulate(const json& args);
    json tool_simulate_file(const json& args);

    struct Options {
        std::vector<std::string> vectors;
        int max_points;
        std::string complex_format;
        int precision;
        int timeout_s;
        std::string log;
        int processes;
    };
    Options parse_options(const json& args) const;
    // Runs netlist_path (netlist is its text) in cwd and collects the results. Every file
    // Xyce produces by default goes to a private directory; save_dir: copy them there.
    json run(const NetlistInfo& info,
             const std::string& netlist,
             const std::filesystem::path& netlist_path,
             const std::filesystem::path& cwd,
             const Options& opt,
             const std::filesystem::path& save_dir = {});
    void refresh_roots();

    Config cfg_;
    PathPolicy policy_;
    std::vector<std::filesystem::path> roots_;  // cfg_.roots + the proxy's upload_dir
    std::string proxy_error_;                   // why the proxy configuration gave no root
};

} // namespace xymcp
