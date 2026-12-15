#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mdp {

// Counts '?' outside quotes/comments (used by COM_STMT_PREPARE).
bool count_prepared_params(const std::string& sql, uint16_t* count);

// Decodes a COM_STMT_EXECUTE payload (starting at statement_id, excluding the
// command byte), substitutes bound parameters into the original SQL, and
// returns a text-protocol SQL statement. `last_types` holds the previous
// parameter type/flag pairs for the new_params_bound_flag=0 case.
bool build_prepared_execute_sql(
    const std::string& sql, const std::string& payload, uint16_t num_params,
    std::vector<uint16_t>* last_types, std::vector<std::string>* long_data,
    std::vector<bool>* long_set, std::string* out, std::string* err);

}  // namespace mdp
