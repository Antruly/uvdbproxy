#pragma once

#include <string>

#include "config.h"
#include "upstream.h"

namespace mdp {

// For a simple single-table UPDATE, find ON UPDATE CURRENT_TIMESTAMP columns
// on the primary, read the value the primary assigned, and append explicit
// assignments to the mirror SQL. Returns true only when a rewritten statement
// was produced. Returns false with an empty *err when the statement is not a
// candidate (no ON UPDATE column, complex syntax, no affected row); *err is
// set only when rewriting was attempted and something went wrong.
bool build_on_update_update_sql(UpstreamConnection& primary, const Config& cfg,
                                const std::string& sql, const std::string& db,
                                std::string* rewritten, std::string* err);

}  // namespace mdp
