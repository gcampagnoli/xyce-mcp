// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "server.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <unistd.h>

#include "process.hpp"
#include "rawfile.hpp"
#include "results.hpp"
#include "version.hpp"

namespace fs = std::filesystem;

namespace xymcp {
namespace {

constexpr int kLongestTimeout = 2000000;  // seconds: still an int in milliseconds

constexpr double kPi = 3.14159265358979323846;

constexpr const char* kSupportedProtocols[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};

constexpr const char* kInstructions =
    "Runs SPICE simulations with the local Xyce. simulate takes the netlist text (first line is "
    "the title; one of .tran/.ac/.dc/.noise/.hb or .op, optionally .step and .measure) plus extra "
    "files (models, subcircuits, data) for .include; simulate_file runs a netlist already on the "
    "server, e.g. one uploaded with proxy__upload. Without any .print line every node voltage and "
    "source current comes back (vectors named as nodes, e.g. OUT, V1#branch); with .print lines "
    "only what they list, expressions and lead currents included (e.g. .print tran V(out) I(R1) "
    "P(R1)). processes > 1 runs Xyce in parallel with mpirun, one MPI process per core: worth it "
    "for large circuits only, small ones are faster with 1. Results are decimated to max_points (min/max computed on every point), followed by "
    ".measure results, errors and warnings. This is Xyce, not ngspice: there are no .control "
    "blocks.";

// Physical cores, what "mpirun --bind-to core" can give: one per set of thread siblings.
int physical_cores() {
    std::set<std::string> cores;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/devices/system/cpu", ec)) {
        std::ifstream f(e.path() / "topology" / "thread_siblings_list");
        std::string siblings;
        if (std::getline(f, siblings)) cores.insert(siblings);
    }
    if (!cores.empty()) return static_cast<int>(cores.size());
    const unsigned n = std::thread::hardware_concurrency();
    return n ? static_cast<int>(n) : 1;
}

struct ToolError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

double round_sig(double v, int digits) {
    if (!std::isfinite(v) || v == 0.0) return v;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*g", digits, v);
    return std::strtod(buf, nullptr);
}

json number(double v, int digits) {
    if (std::isnan(v)) return nullptr;
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    return round_sig(v, digits);
}

// Every point, or max_points of them evenly spread (first and last included).
std::vector<std::size_t> pick_indices(std::size_t n, std::size_t max_points) {
    std::vector<std::size_t> idx;
    if (n <= max_points) {
        for (std::size_t i = 0; i < n; ++i) idx.push_back(i);
        return idx;
    }
    idx.reserve(max_points);
    for (std::size_t k = 0; k < max_points; ++k)
        idx.push_back(static_cast<std::size_t>(std::llround(static_cast<double>(k) * (n - 1) / (max_points - 1))));
    return idx;
}

bool vector_matches(const std::string& name, const std::string& query) {
    const std::string n = lower(name), q = lower(query);
    if (n == q || n == "v(" + q + ")" || "v(" + n + ")" == q) return true;
    const std::string branch = "#branch";
    if (q.size() > branch.size() && q.compare(q.size() - branch.size(), branch.size(), branch) == 0)
        return n == "i(" + q.substr(0, q.size() - branch.size()) + ")";
    if (q.size() > 3 && q.rfind("i(", 0) == 0 && q.back() == ')')
        return n == q.substr(2, q.size() - 3) + branch;
    return false;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw ToolError("cannot read " + p.string());
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void write_file(const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) throw ToolError("cannot write " + p.string());
    f << text;
    if (!f) throw ToolError("cannot write " + p.string());
}

json result_text(const json& payload, bool is_error) {
    return json{{"content", json::array({json{{"type", "text"}, {"text", payload.dump()}}})},
                {"isError", is_error}};
}

json common_properties() {
    return json{
        {"vectors", {{"type", "array"},
                     {"items", {{"type", "string"}}},
                     {"description", "Vectors to return, e.g. [\"out\", \"v(in)\", \"i(v1)\", \"P(R1)\"]; "
                                     "the scale (time, frequency, sweep) always comes back. Default: all."}}},
        {"max_points", {{"type", "integer"},
                        {"minimum", 2},
                        {"description", "Points returned per vector (evenly decimated, min/max still from "
                                        "every point). Default 500."}}},
        {"complex_format", {{"type", "string"},
                            {"enum", {"db", "magphase", "reim"}},
                            {"description", "Complex results (AC, noise): db = dB + phase in degrees (default), "
                                            "magphase = magnitude + phase, reim = [re, im] pairs."}}},
        {"precision", {{"type", "integer"},
                       {"minimum", 3},
                       {"maximum", 17},
                       {"description", "Significant digits of returned numbers. Default 6."}}},
        {"timeout_s", {{"type", "integer"},
                       {"minimum", 0},
                       {"description", "Seconds before Xyce is killed, 0 = no timeout. Default: no "
                                       "timeout, unless xyce_info says otherwise."}}},
        {"processes", {{"type", "integer"},
                       {"minimum", 1},
                       {"description", "MPI processes: above 1 Xyce runs in parallel under mpirun. For "
                                       "large circuits; xyce_info lists the default and the maximum."}}},
        {"log", {{"type", "string"},
                 {"enum", {"auto", "full", "none"}},
                 {"description", "Xyce output: auto = its tail when something went wrong (default), "
                                 "full = all of it, none."}}},
    };
}

} // namespace

Server::Server(Config cfg) : cfg_(std::move(cfg)) {
    if (cfg_.max_processes <= 0) cfg_.max_processes = physical_cores();
    cfg_.default_processes = std::clamp(cfg_.default_processes, 1, cfg_.max_processes);
    policy_.unsafe = cfg_.unsafe;
    for (auto* list : {&cfg_.roots, &cfg_.include_dirs}) {
        for (auto& d : *list) {
            std::error_code ec;
            d = fs::weakly_canonical(d, ec);
        }
    }
    refresh_roots();
}

void Server::refresh_roots() {
    roots_ = cfg_.roots;
    proxy_error_.clear();
    if (!cfg_.proxy_config.empty()) {
        try {
            std::ifstream f(cfg_.proxy_config);
            if (!f) throw std::runtime_error("cannot read " + cfg_.proxy_config.string());
            // mcp-proxy-server.json allows comments.
            const json j = json::parse(f, nullptr, true, true);
            const std::string dir = j.is_object() ? j.value("upload_dir", std::string()) : std::string();
            if (dir.empty()) throw std::runtime_error("no upload_dir in " + cfg_.proxy_config.string());
            fs::path p = dir;
            if (p.is_relative()) p = cfg_.proxy_config.parent_path() / p;  // as the proxy resolves it
            std::error_code ec;
            p = fs::weakly_canonical(p, ec);
            if (std::find(roots_.begin(), roots_.end(), p) == roots_.end()) roots_.push_back(p);
        } catch (const std::exception& e) {
            proxy_error_ = std::string("proxy configuration: ") + e.what();
        }
    }
    policy_.allowed_dirs = roots_;
    policy_.allowed_dirs.insert(policy_.allowed_dirs.end(), cfg_.include_dirs.begin(), cfg_.include_dirs.end());
}

std::optional<json> Server::handle(const json& msg) {
    if (!msg.is_object() || !msg.contains("method")) {
        if (msg.is_object() && msg.contains("id")) {
            // A response to a request we never sent: ignore it.
            return std::nullopt;
        }
        return json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32600}, {"message", "invalid request"}}}};
    }
    const std::string method = msg.value("method", "");
    const bool notification = !msg.contains("id");
    const json id = notification ? json() : msg["id"];
    const json params = msg.value("params", json::object());

    auto reply = [&](json result) -> std::optional<json> {
        if (notification) return std::nullopt;
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
    };
    auto fail = [&](int code, const std::string& message) -> std::optional<json> {
        if (notification) return std::nullopt;
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
    };

    try {
        if (method == "initialize") {
            std::string version = kSupportedProtocols[0];
            const std::string asked = params.value("protocolVersion", "");
            for (const char* v : kSupportedProtocols)
                if (asked == v) version = v;
            return reply({{"protocolVersion", version},
                          {"capabilities", {{"tools", {{"listChanged", false}}}}},
                          {"serverInfo", {{"name", "xyce-mcp"}, {"version", XYCE_MCP_VERSION}}},
                          {"instructions", kInstructions}});
        }
        if (method == "ping") return reply(json::object());
        if (method == "tools/list") return reply({{"tools", tools()}});
        if (method == "tools/call") {
            const std::string name = params.value("name", "");
            json args = params.value("arguments", json::object());
            if (args.is_null()) args = json::object();
            if (!args.is_object()) return fail(-32602, "arguments must be an object");
            return reply(call_tool(name, args));
        }
        if (method == "resources/list") return reply({{"resources", json::array()}});
        if (method == "prompts/list") return reply({{"prompts", json::array()}});
        if (method.rfind("notifications/", 0) == 0) return std::nullopt;
        return fail(-32601, "method not found: " + method);
    } catch (const std::exception& e) {
        return fail(-32603, e.what());
    }
}

json Server::tools() const {
    json simulate_props = common_properties();
    simulate_props["netlist"] = {
        {"type", "string"},
        {"description", "Xyce netlist. The first line is the title. Include one analysis (.tran, "
                        ".ac, .dc, .noise, .hb or .op), optionally .step, .measure and .print."}};
    simulate_props["files"] = {
        {"type", "object"},
        {"additionalProperties", {{"type", "string"}}},
        {"description", "Extra files written next to the netlist, by relative name: model "
                        "libraries, subcircuits, PWL data, ... e.g. {\"models/opamp.lib\": \"...\"} "
                        "for '.include models/opamp.lib'."}};

    json file_props = common_properties();
    file_props["path"] = {
        {"type", "string"},
        {"description", "Netlist on the server: an absolute path, or a path relative to one of the "
                        "directories xyce_info lists as roots. It runs in its own directory, so "
                        "relative .include and data files are found next to it."}};
    file_props["save_outputs"] = {
        {"type", "boolean"},
        {"description", "Also keep the files Xyce produced (rawfile or .print tables, .measure "
                        "results, ...) next to the netlist, as NAME.* (download them, e.g. with "
                        "proxy__download). Default false."}};

    return json::array({
        json{{"name", "xyce_info"},
             {"description", "Xyce version and capabilities, the directories simulate_file may use "
                             "and the limits of this server."},
             {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
             {"annotations", {{"readOnlyHint", true}}}},
        json{{"name", "simulate"},
             {"description", "Run a SPICE netlist with Xyce and return the analysis vectors, "
                             ".measure results, errors and warnings."},
             {"inputSchema", {{"type", "object"}, {"properties", simulate_props}, {"required", {"netlist"}}}}},
        json{{"name", "simulate_file"},
             {"description", "Run a netlist file that is already on the server (for instance uploaded "
                             "with proxy__upload) and return its results like simulate."},
             {"inputSchema", {{"type", "object"}, {"properties", file_props}, {"required", {"path"}}}}},
    });
}

json Server::call_tool(const std::string& name, const json& args) {
    try {
        if (name == "xyce_info") return tool_info();
        if (name == "simulate") return tool_simulate(args);
        if (name == "simulate_file") return tool_simulate_file(args);
        return result_text(json{{"error", "unknown tool: " + name}}, true);
    } catch (const ToolError& e) {
        return result_text(json{{"ok", false}, {"error", e.what()}}, true);
    } catch (const json::exception& e) {
        return result_text(json{{"ok", false}, {"error", std::string("bad arguments: ") + e.what()}}, true);
    }
}

json Server::tool_info() {
    refresh_roots();
    TempDir tmp;
    const auto r = run_process({cfg_.xyce, "-v"}, tmp.path(), 10000, 65536);
    json roots = json::array(), includes = json::array();
    for (const auto& d : roots_) roots.push_back(d.string());
    for (const auto& d : cfg_.include_dirs) includes.push_back(d.string());
    json info{
        {"server", std::string("xyce-mcp ") + XYCE_MCP_VERSION},
        {"xyce", cfg_.xyce},
        {"roots", roots},
        {"include_dirs", includes},
        {"netlist_checks", !cfg_.unsafe},
        {"default_timeout_s", cfg_.default_timeout_s},
        {"max_timeout_s", cfg_.max_timeout_s},
        {"default_max_points", cfg_.default_max_points},
        {"max_points", cfg_.max_points_limit},
        {"mpirun", cfg_.mpirun},
        {"bind_to", cfg_.bind_to},
        {"default_processes", cfg_.default_processes},
        {"max_processes", cfg_.max_processes},
    };
    if (!cfg_.proxy_config.empty()) info["proxy_config"] = cfg_.proxy_config.string();
    if (!proxy_error_.empty()) info["roots_error"] = proxy_error_;
    if (!r.started) {
        info["error"] = r.error;
        return result_text(info, true);
    }
    std::string version = r.output;
    while (!version.empty() && std::isspace(static_cast<unsigned char>(version.back()))) version.pop_back();
    info["version"] = version;
    const auto caps = run_process({cfg_.xyce, "-capabilities"}, tmp.path(), 10000, 65536);
    if (caps.started) {
        json list = json::array();
        std::istringstream is(caps.output);
        std::string line;
        while (std::getline(is, line))
            if (!line.empty()) list.push_back(line);
        info["capabilities"] = list;
    }
    return result_text(info, false);
}

Server::Options Server::parse_options(const json& args) const {
    Options o;
    if (args.contains("vectors") && !args["vectors"].is_null()) {
        if (!args["vectors"].is_array()) throw ToolError("vectors must be an array of strings");
        for (const auto& v : args["vectors"]) {
            if (!v.is_string()) throw ToolError("vectors must be an array of strings");
            o.vectors.push_back(v.get<std::string>());
        }
    }
    o.max_points = args.value("max_points", cfg_.default_max_points);
    o.max_points = std::clamp(o.max_points, 2, cfg_.max_points_limit);
    o.complex_format = args.value("complex_format", std::string("db"));
    if (o.complex_format != "db" && o.complex_format != "magphase" && o.complex_format != "reim")
        throw ToolError("complex_format must be db, magphase or reim");
    o.precision = std::clamp(args.value("precision", 6), 3, 17);
    // 0 = no timeout; a server limit (--max-timeout) applies to that too.
    o.timeout_s = std::clamp(args.value("timeout_s", cfg_.default_timeout_s), 0, kLongestTimeout);
    if (cfg_.max_timeout_s > 0 && (o.timeout_s == 0 || o.timeout_s > cfg_.max_timeout_s))
        o.timeout_s = cfg_.max_timeout_s;
    o.processes = std::clamp(args.value("processes", cfg_.default_processes), 1, cfg_.max_processes);
    o.log = args.value("log", std::string("auto"));
    if (o.log != "auto" && o.log != "full" && o.log != "none") throw ToolError("log must be auto, full or none");
    return o;
}

json Server::tool_simulate(const json& args) {
    if (!args.contains("netlist") || !args["netlist"].is_string()) throw ToolError("netlist (string) is required");
    const Options opt = parse_options(args);
    const std::string netlist = args["netlist"].get<std::string>();
    refresh_roots();  // the shared folder may be .included from

    TempDir tmp;
    const fs::path dir = tmp.path();
    const fs::path cir = dir / "circuit.cir";

    if (args.contains("files") && !args["files"].is_null()) {
        if (!args["files"].is_object()) throw ToolError("files must be an object {name: content}");
        for (const auto& [name, content] : args["files"].items()) {
            if (!content.is_string()) throw ToolError("files: the content of '" + name + "' must be a string");
            const fs::path rel = fs::path(name).lexically_normal();
            if (name.empty() || rel.is_absolute() || rel.empty() || *rel.begin() == ".." || rel == "circuit.cir")
                throw ToolError("files: invalid name '" + name + "' (relative, no '..', not circuit.cir)");
            const std::string text = content.get<std::string>();
            NetlistInfo ignored;
            const std::string why = check_netlist(text, policy_, dir, ignored, false);
            if (!why.empty()) throw ToolError("files: " + name + ": " + why);
            fs::create_directories((dir / rel).parent_path());
            write_file(dir / rel, text);
        }
    }

    NetlistInfo info;
    const std::string why = check_netlist(netlist, policy_, dir, info);
    if (!why.empty()) throw ToolError("netlist refused: " + why);
    write_file(cir, netlist);
    json out = run(info, netlist, cir, dir, opt);
    return result_text(out, !out.value("ok", false));
}

json Server::tool_simulate_file(const json& args) {
    if (!args.contains("path") || !args["path"].is_string()) throw ToolError("path (string) is required");
    refresh_roots();
    if (roots_.empty() && !cfg_.unsafe)
        throw ToolError(proxy_error_.empty()
                            ? "simulate_file is disabled: the server was started without --root or --proxy-config"
                            : "simulate_file is disabled: " + proxy_error_);
    const Options opt = parse_options(args);
    const fs::path asked = args["path"].get<std::string>();

    fs::path file;
    std::error_code ec;
    if (asked.is_absolute()) {
        file = fs::weakly_canonical(asked, ec);
    } else {
        for (const auto& r : roots_) {
            const fs::path cand = fs::weakly_canonical(r / asked, ec);
            if (!ec && fs::is_regular_file(cand, ec)) {
                file = cand;
                break;
            }
        }
    }
    if (file.empty() || !fs::is_regular_file(file, ec)) {
        std::string where;
        for (const auto& r : roots_) where += (where.empty() ? "" : ", ") + r.string();
        throw ToolError("no such netlist file: " + asked.string() + " (roots: " + (where.empty() ? "none" : where) +
                        (asked.is_absolute() ? "" : "; relative paths are relative to a root") + ")");
    }
    bool inside = cfg_.unsafe;
    for (const auto& r : roots_) inside = inside || path_within(file, r);
    if (!inside) throw ToolError("the file " + file.string() + " is outside the allowed roots");

    const fs::path dir = file.parent_path();
    const std::string text = read_file(file);
    NetlistInfo info;
    const std::string why = check_netlist(text, policy_, dir, info);
    if (!why.empty()) throw ToolError("netlist refused: " + why);

    const bool save = args.value("save_outputs", false);
    json out = run(info, text, file, dir, opt, save ? dir : fs::path());
    return result_text(out, !out.value("ok", false));
}

json Server::run(const NetlistInfo& info, const std::string& netlist, const fs::path& netlist_path,
                 const fs::path& cwd, const Options& opt, const fs::path& save_dir) {
    TempDir tmp;
    const fs::path out_dir = tmp.path() / "out";
    fs::create_directory(out_dir);
    const std::string base = netlist_path.stem().string();

    // A .noise analysis writes its spectra only through .print: add one when missing.
    fs::path cir = netlist_path;
    bool print = info.has_print;
    if (info.has_noise && !info.has_noise_print) {
        cir = tmp.path() / netlist_path.filename();
        write_file(cir, add_line(netlist, ".print noise onoise inoise"));
        print = true;
    }

    // -o keeps every output file (also the ones .print names) under our basename; -r, which
    // replaces the .print output, gives all the node voltages when there is no .print.
    std::vector<std::string> argv;
    if (opt.processes > 1) {
        argv = {cfg_.mpirun, "-np", std::to_string(opt.processes), "--bind-to", cfg_.bind_to, "--report-bindings"};
        // mcp-proxy-server may run its services as root, which Open MPI refuses by default.
        if (geteuid() == 0) argv.push_back("--allow-run-as-root");
    }
    argv.insert(argv.end(), {cfg_.xyce, "-quiet", "-o", (out_dir / base).string()});
    if (!print) {
        argv.push_back("-r");
        argv.push_back((out_dir / (base + ".raw")).string());
    }
    argv.push_back(cir.string());

    const auto started = std::chrono::steady_clock::now();
    const ProcessResult pr = run_process(argv, cwd, opt.timeout_s * 1000, cfg_.max_output);
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    json out;
    if (!pr.started) {
        out["ok"] = false;
        out["error"] = pr.error;
        return out;
    }

    std::vector<fs::path> produced;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(out_dir, ec))
        if (e.is_regular_file()) produced.push_back(e.path());
    std::sort(produced.begin(), produced.end());

    // Sort them out: rawfiles and tables become plots, .measure files measurements, the rest
    // (.four, .fft, .sens, ...) comes back as text.
    static const std::regex measure_re(R"(\.(mt|ms|ma)([0-9]+)$)");
    std::vector<RawPlot> plots;
    std::vector<std::string> result_errors;
    json meas = json::array(), files = json::object();
    std::size_t text_budget = 20000;
    for (const auto& f : produced) {
        const std::string name = f.filename().string();
        const std::string ext = lower(f.extension().string());
        try {
            std::smatch m;
            if (ext == ".raw") {
                for (auto& p : read_rawfile(f.string())) plots.push_back(std::move(p));
                continue;
            }
            const std::string text = read_file(f);
            if (std::regex_search(name, m, measure_re)) {
                for (const auto& v : parse_measures(text)) {
                    json j{{"name", v.name}, {"step", std::stoi(m[2].str())}};
                    if (v.failed) j["failed"] = true;
                    else j["value"] = number(v.value, opt.precision);
                    if (meas.size() < 1000) meas.push_back(std::move(j));
                }
                continue;
            }
            if (ext == ".prn" || ext == ".csv") {
                auto tables = parse_table(text, name);
                if (!tables.empty()) {
                    for (auto& p : tables) plots.push_back(std::move(p));
                    continue;
                }
            }
            if (text_budget == 0 || text.find('\0') != std::string::npos) continue;
            const std::size_t take = std::min<std::size_t>({text.size(), text_budget, 6000});
            files[name] = take < text.size() ? text.substr(0, take) + "\n[...]" : text;
            text_budget -= take;
        } catch (const std::exception& e) {
            result_errors.push_back(name + ": " + e.what());
        }
    }

    json saved = json::array();
    if (!save_dir.empty())
        for (const auto& f : produced) {
            const fs::path to = save_dir / f.filename();
            // Never replace the netlist itself.
            if (fs::equivalent(to, netlist_path, ec)) continue;
            if (fs::copy_file(f, to, fs::copy_options::overwrite_existing, ec)) saved.push_back(to.string());
            else result_errors.push_back("cannot write " + to.string() + ": " + ec.message());
        }

    // How many points each vector gets, within the per-call budget.
    std::size_t selected_total = 0;
    std::vector<std::vector<std::size_t>> selected(plots.size());
    json missing = json::array();
    for (const auto& q : opt.vectors) {
        bool found = false;
        for (const auto& p : plots)
            for (const auto& v : p.vectors) found = found || vector_matches(v.name, q);
        if (!found) missing.push_back(q);
    }
    for (std::size_t i = 0; i < plots.size(); ++i) {
        const auto& p = plots[i];
        for (std::size_t k = 0; k < p.vectors.size(); ++k) {
            bool keep = opt.vectors.empty() || k == 0;
            for (const auto& q : opt.vectors) keep = keep || vector_matches(p.vectors[k].name, q);
            if (keep) selected[i].push_back(k);
        }
        for (std::size_t k : selected[i]) selected_total += p.vectors[k].cplx.empty() ? 1 : 2;
    }
    std::size_t max_points = static_cast<std::size_t>(opt.max_points);
    if (selected_total > 0 && max_points * selected_total > cfg_.max_values)
        max_points = std::max<std::size_t>(2, cfg_.max_values / selected_total);

    json jplots = json::array();
    std::size_t returned_values = 0;
    for (std::size_t i = 0; i < plots.size(); ++i) {
        const auto& p = plots[i];
        const auto idx = pick_indices(p.points, max_points);
        // A long .step sweep has a plot per step: stop when the call's budget is used up.
        if (returned_values + idx.size() * selected[i].size() > 2 * cfg_.max_values) break;
        returned_values += idx.size() * selected[i].size();
        json jp{{"name", p.name}, {"complex", p.complex}, {"points", p.points},
                {"returned_points", idx.size()}};
        json jv = json::array();
        for (std::size_t k : selected[i]) {
            const auto& v = p.vectors[k];
            json o{{"name", v.name}};
            if (!v.type.empty()) o["type"] = v.type;
            const bool complex = !v.cplx.empty();
            const bool real_scale = complex && k == 0 &&
                                    std::all_of(v.cplx.begin(), v.cplx.end(), [](auto c) { return c.imag() == 0.0; });
            if (!complex || real_scale) {
                std::vector<double> vals;
                if (!complex) vals = v.real;
                else for (auto c : v.cplx) vals.push_back(c.real());
                if (!vals.empty()) {
                    const auto [mn, mx] = std::minmax_element(vals.begin(), vals.end());
                    o["min"] = number(*mn, opt.precision);
                    o["max"] = number(*mx, opt.precision);
                    o["last"] = number(vals.back(), opt.precision);
                }
                json a = json::array();
                for (auto j : idx) a.push_back(number(vals[j], opt.precision));
                o["values"] = std::move(a);
            } else if (opt.complex_format == "reim") {
                json a = json::array();
                for (auto j : idx)
                    a.push_back(json::array({number(v.cplx[j].real(), opt.precision),
                                             number(v.cplx[j].imag(), opt.precision)}));
                o["values"] = std::move(a);
            } else {
                const bool db = opt.complex_format == "db";
                json mag = json::array(), ph = json::array();
                double peak = -HUGE_VAL;
                for (const auto& c : v.cplx) peak = std::max(peak, std::abs(c));
                for (auto j : idx) {
                    const double m = std::abs(v.cplx[j]);
                    mag.push_back(number(db ? 20.0 * std::log10(m) : m, opt.precision));
                    ph.push_back(number(std::arg(v.cplx[j]) * 180.0 / kPi, opt.precision));
                }
                if (!v.cplx.empty()) o[db ? "max_db" : "max_mag"] = number(db ? 20.0 * std::log10(peak) : peak, opt.precision);
                o[db ? "db" : "mag"] = std::move(mag);
                o["phase_deg"] = std::move(ph);
            }
            jv.push_back(std::move(o));
        }
        jp["vectors"] = std::move(jv);
        jplots.push_back(std::move(jp));
    }

    const LogSummary log = summarize_log(pr.output);
    const bool nothing = plots.empty() && meas.empty() && files.empty();
    const bool ok = !pr.timed_out && pr.exited && pr.exit_code == 0 && result_errors.empty() && !nothing;

    out["ok"] = ok;
    if (pr.cancelled) out["error"] = "interrupted: the server is closing";
    else if (pr.timed_out) out["error"] = "Xyce killed after " + std::to_string(opt.timeout_s) + " s (timeout_s)";
    else if (!pr.exited) out["error"] = "Xyce died with signal " + std::to_string(pr.signal);
    else if (pr.exit_code != 0) out["error"] = "Xyce exited with status " + std::to_string(pr.exit_code);
    else if (nothing) out["error"] = "no results: does the netlist have an analysis (.tran, .ac, .dc, .op, ...)?";
    out["elapsed_s"] = round_sig(elapsed, 3);
    out["processes"] = opt.processes;
    if (opt.processes > 1) {
        // --report-bindings: "[host:pid] Rank 0 bound to package[0][core:L0]"
        json bindings = json::array();
        std::istringstream is(pr.output);
        std::string line;
        while (std::getline(is, line)) {
            const auto at = line.find("Rank ");
            if (at != std::string::npos && line.find(" bound ", at) != std::string::npos)
                bindings.push_back(line.substr(at));
        }
        out["bindings"] = std::move(bindings);
    }
    if (jplots.size() < plots.size()) out["plots_omitted"] = plots.size() - jplots.size();
    out["plots"] = std::move(jplots);
    if (!missing.empty()) out["missing_vectors"] = missing;
    if (max_points < static_cast<std::size_t>(opt.max_points)) out["max_points_reduced_to"] = max_points;
    out["measurements"] = std::move(meas);
    if (!files.empty()) out["files"] = std::move(files);
    if (!save_dir.empty()) out["saved_files"] = std::move(saved);
    json errors = log.errors;
    for (const auto& e : result_errors) errors.push_back(e);
    out["errors"] = std::move(errors);
    out["warnings"] = log.warnings;

    const bool troubled = !ok || !log.errors.empty();
    if (opt.log == "full" || (opt.log == "auto" && troubled)) {
        const std::size_t limit = opt.log == "full" ? 200000 : 6000;
        std::string text = pr.output;
        if (text.size() > limit) text = "[...]\n" + text.substr(text.size() - limit);
        out["log"] = text;
        if (pr.output_truncated) out["log_truncated"] = true;
    }
    return out;
}

} // namespace xymcp
