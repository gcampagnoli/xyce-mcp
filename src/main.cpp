// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
//
// xyce-mcp: an MCP server (stdio, newline-delimited JSON-RPC) that runs SPICE
// simulations with the local Xyce.

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include <unistd.h>

#include "process.hpp"
#include "server.hpp"
#include "version.hpp"

namespace {

// Closing: the handler kills the Xyce that is running; when the server is busy the main loop
// then unwinds (temporary directories removed), when it is idle there is nothing to clean up.
volatile std::sig_atomic_t g_busy = 0;
volatile std::sig_atomic_t g_signal = 0;

extern "C" void on_signal(int sig) {
    g_signal = sig;
    xymcp::request_stop();
    if (!g_busy) _exit(128 + sig);
}

void install_signal_handlers() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART: poll() and read() return at once
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    struct sigaction old;
    if (sigaction(SIGHUP, nullptr, &old) == 0 && old.sa_handler != SIG_IGN)  // not under nohup
        sigaction(SIGHUP, &sa, nullptr);
}

void usage(std::ostream& os) {
    os << "usage: xyce-mcp [options]\n"
          "\n"
          "MCP server (stdio) running SPICE simulations with Xyce.\n"
          "\n"
          "  --xyce PATH          Xyce executable (default: Xyce from PATH, or $XYCE_MCP_XYCE)\n"
          "  --root DIR           directory whose netlists simulate_file may run (repeatable);\n"
          "                       without any (and without --proxy-config), simulate_file is disabled\n"
          "  --proxy-config FILE  mcp-proxy-server.json: its upload_dir, the shared folder of the\n"
          "                       proxy, is a root too (read again at every call)\n"
          "  --include-dir DIR    extra directory netlists may .include from (repeatable)\n"
          "  --mpirun PATH        mpirun executable (default: mpirun from PATH)\n"
          "  --processes N        default MPI processes per simulation (default 1: without mpirun)\n"
          "  --max-processes N    largest number a client may ask for (default: the physical cores)\n"
          "  --bind-to WHAT       mpirun --bind-to (default core; none when simulations run together)\n"
          "  --timeout S          default simulation timeout in seconds (default 0: none)\n"
          "  --max-timeout S      largest timeout a client may ask for (default 0: no limit)\n"
          "  --max-points N       default points returned per vector (default 500)\n"
          "  --allow-unsafe       skip the netlist checks (paths outside the\n"
          "                       allowed directories): only for trusted clients\n"
          "  --version            print the version and exit\n"
          "  -h, --help           this help\n";
}

int to_int(const char* opt, const char* v, long min = 1) {
    char* end = nullptr;
    const long n = std::strtol(v, &end, 10);
    if (!end || *end || n < min || n > 1000000000) {
        std::cerr << "xyce-mcp: " << opt << ": not a valid number: " << v << "\n";
        std::exit(2);
    }
    return static_cast<int>(n);
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    install_signal_handlers();
    std::ios::sync_with_stdio(false);

    xymcp::Config cfg;
    if (const char* env = std::getenv("XYCE_MCP_XYCE"); env && *env) cfg.xyce = env;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "xyce-mcp: " << a << " needs a value\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--xyce") cfg.xyce = value();
        else if (a == "--root") cfg.roots.emplace_back(value());
        else if (a == "--proxy-config") cfg.proxy_config = value();
        else if (a == "--include-dir") cfg.include_dirs.emplace_back(value());
        else if (a == "--mpirun") cfg.mpirun = value();
        else if (a == "--processes") cfg.default_processes = to_int("--processes", value());
        else if (a == "--max-processes") cfg.max_processes = to_int("--max-processes", value());
        else if (a == "--bind-to") cfg.bind_to = value();
        else if (a == "--timeout") cfg.default_timeout_s = to_int("--timeout", value(), 0);
        else if (a == "--max-timeout") cfg.max_timeout_s = to_int("--max-timeout", value(), 0);
        else if (a == "--max-points") cfg.default_max_points = to_int("--max-points", value());
        else if (a == "--allow-unsafe") cfg.unsafe = true;
        else if (a == "--version") {
            std::cout << "xyce-mcp " << XYCE_MCP_VERSION << "\n";
            return 0;
        } else if (a == "-h" || a == "--help") {
            usage(std::cout);
            return 0;
        } else {
            std::cerr << "xyce-mcp: unknown option " << a << "\n";
            usage(std::cerr);
            return 2;
        }
    }
    if (cfg.max_timeout_s > 0 && cfg.default_timeout_s > cfg.max_timeout_s) cfg.max_timeout_s = cfg.default_timeout_s;
    if (cfg.default_max_points < 2) cfg.default_max_points = 2;
    if (cfg.default_max_points > cfg.max_points_limit) cfg.max_points_limit = cfg.default_max_points;

    xymcp::Server server(std::move(cfg));
    std::string line;
    while (!xymcp::stop_requested() && std::getline(std::cin, line)) {
        if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
        xymcp::json msg;
        try {
            msg = xymcp::json::parse(line);
        } catch (const xymcp::json::parse_error& e) {
            const xymcp::json err{{"jsonrpc", "2.0"},
                                  {"id", nullptr},
                                  {"error", {{"code", -32700}, {"message", std::string("parse error: ") + e.what()}}}};
            std::cout << err.dump() << "\n" << std::flush;
            continue;
        }
        g_busy = 1;
        const auto resp = server.handle(msg);
        g_busy = 0;
        if (resp) std::cout << resp->dump(-1, ' ', false, xymcp::json::error_handler_t::replace) << "\n" << std::flush;
    }
    return g_signal ? 128 + g_signal : 0;
}
