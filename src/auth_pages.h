#pragma once

#include <string>

namespace mdp {

// Embedded first-run and login pages. Built once on first use, so serving a
// page is a reference copy. All user-facing text is Chinese to match the
// console; the shell (style/markup) is shared by both documents.
const std::string& setup_page_html();
const std::string& login_page_html();

}  // namespace mdp
