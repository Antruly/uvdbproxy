#pragma once

namespace mdp {

// The single-page admin console served at "/". Defined in console_html.cpp so
// dashboard.cpp stays focused on routing and session handling.
extern const char kDashboardHtml[];

}  // namespace mdp
