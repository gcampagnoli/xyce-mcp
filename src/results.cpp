// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#include "results.hpp"

#include <cctype>
#include <cstdlib>
#include <sstream>

namespace xymcp {
namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Splits on commas or blanks outside parentheses and braces: V(a,b), {v(a) - v(b)}.
std::vector<std::string> split(const std::string& line, bool csv) {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : line) {
        if (c == '(' || c == '{') ++depth;
        if ((c == ')' || c == '}') && depth > 0) --depth;
        const bool separator = depth == 0 && (csv ? c == ',' : std::isspace(static_cast<unsigned char>(c)) != 0);
        if (separator) {
            if (csv || !cur.empty()) out.push_back(cur);
            cur.clear();
        } else if (c != '\r') {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool parse_number(const std::string& s, double& v) {
    char* end = nullptr;
    v = std::strtod(s.c_str(), &end);
    if (!end || end == s.c_str()) return false;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    return *end == '\0';
}

// Re(X) -> X when part is "re(", empty otherwise.
std::string inner(const std::string& name, const char* part) {
    if (name.size() < 5 || name.back() != ')' || lower(name.substr(0, 3)) != part) return {};
    return name.substr(3, name.size() - 4);
}

RawPlot make_plot(const std::vector<std::string>& header, const std::vector<std::vector<double>>& columns,
                  std::size_t first, const std::string& name) {
    RawPlot p;
    p.name = name;
    p.points = columns.empty() ? 0 : columns[0].size();
    for (std::size_t k = first; k < header.size(); ++k) {
        const std::string re = inner(header[k], "re(");
        if (!re.empty() && k + 1 < header.size() && inner(header[k + 1], "im(") == re) {
            RawVector v{re, "complex", {}, {}};
            for (std::size_t i = 0; i < p.points; ++i) v.cplx.emplace_back(columns[k][i], columns[k + 1][i]);
            p.vectors.push_back(std::move(v));
            p.complex = true;
            ++k;
        } else {
            p.vectors.push_back(RawVector{header[k], "", columns[k], {}});
        }
    }
    return p;
}

} // namespace

std::vector<RawPlot> parse_table(const std::string& text, const std::string& name) {
    std::istringstream is(text);
    std::string line;
    if (!std::getline(is, line)) return {};
    const bool csv = line.find(',') != std::string::npos && line.rfind("Index", 0) != 0;
    const std::vector<std::string> header = split(line, csv);
    if (header.empty()) return {};
    const bool indexed = header[0] == "Index";
    const std::size_t first = indexed ? 1 : 0;

    std::vector<RawPlot> plots;
    std::vector<std::vector<double>> columns(header.size());
    double start = 0.0, previous = 0.0;
    auto finish = [&]() {
        if (!columns.empty() && !columns[0].empty()) plots.push_back(make_plot(header, columns, first, name));
        for (auto& c : columns) c.clear();
    };
    while (std::getline(is, line)) {
        if (line.rfind("End of ", 0) == 0) break;
        const auto fields = split(line, csv);
        if (fields.size() != header.size()) continue;
        std::vector<double> row(fields.size());
        bool numbers = true;
        for (std::size_t k = 0; k < fields.size(); ++k) numbers = numbers && parse_number(fields[k], row[k]);
        if (!numbers) continue;
        // A new step: Index restarts; without it, time goes back to where it started.
        if (!columns[0].empty()) {
            const bool restart = indexed ? row[0] == 0.0
                                         : lower(header[0]) == "time" && row[0] < previous && row[0] == start;
            if (restart) finish();
        }
        if (columns[0].empty()) start = row[0];
        previous = row[0];
        for (std::size_t k = 0; k < row.size(); ++k) columns[k].push_back(row[k]);
    }
    finish();
    return plots;
}

std::vector<Measure> parse_measures(const std::string& text) {
    std::vector<Measure> out;
    std::istringstream is(text);
    std::string line;
    while (std::getline(is, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::istringstream left(line.substr(0, eq)), right(line.substr(eq + 1));
        std::string name, value;
        left >> name;
        right >> value;
        if (name.empty() || value.empty()) continue;
        Measure m{name, false, 0.0};
        if (value == "FAILED") m.failed = true;
        else if (!parse_number(value, m.value)) continue;
        out.push_back(std::move(m));
    }
    return out;
}

} // namespace xymcp
