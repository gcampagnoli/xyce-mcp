// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Giovanni Campagnoli
#pragma once

#include <string>
#include <vector>

#include "rawfile.hpp"

namespace xymcp {

// Parses a .print table of Xyce (format std: blank separated; csv: comma separated). The
// Index column is dropped, adjacent Re(X) Im(X) columns become the complex vector X, and
// every step of a .step sweep is a plot of its own. Returns nothing when the text is not
// such a table.
std::vector<RawPlot> parse_table(const std::string& text, const std::string& name);

struct Measure {
    std::string name;
    bool failed = false;
    double value = 0.0;
};

// Parses a .measure result file (.mt0, .ms0, .ma0): "NAME = value" or "NAME = FAILED".
std::vector<Measure> parse_measures(const std::string& text);

} // namespace xymcp
