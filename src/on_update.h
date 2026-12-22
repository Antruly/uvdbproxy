#pragma once

#include <string>

#include "config.h"
#include "upstream.h"

namespace mdp {

// For a simple single-table UPDATE (with or without WHERE), find timestamp
// columns whose value comes from the server clock (unassigned ON UPDATE, or
// explicit NOW()/CURRENT_TIMESTAMP in SET), read the value the primary
// assigned, and replace/add explicit assignments in the mirror SQL. Returns
// true only when a rewritten statement was produced. Returns false with an
// empty *err when the statement is not a candidate; *err is set only when
// rewriting was attempted and something went wrong.
bool build_on_update_update_sql(UpstreamConnection& primary, const Config& cfg,
                                const std::string& sql, const std::string& db,
                                std::string* rewritten, std::string* err);

}  // namespace mdp
