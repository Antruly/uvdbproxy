# Embeds web/console.html into a C++ translation unit as a raw string literal.
# Invoked at build time so edits to the HTML are picked up automatically.
if(NOT DEFINED INPUT OR NOT DEFINED OUTPUT)
  message(FATAL_ERROR "embed_html.cmake requires -DINPUT=<html> -DOUTPUT=<cpp>")
endif()

file(READ "${INPUT}" CONSOLE_HTML)

set(CONSOLE_CPP "// Generated from web/console.html by cmake/embed_html.cmake. Do not edit.\n")
string(APPEND CONSOLE_CPP "#include \"console_html.h\"\n\nnamespace mdp {\n\n")
string(APPEND CONSOLE_CPP "const char kDashboardHtml[] = R\"HTML(\n")
string(APPEND CONSOLE_CPP "${CONSOLE_HTML}")
string(APPEND CONSOLE_CPP "\n)HTML\";\n\n}  // namespace mdp\n")

get_filename_component(OUT_DIR "${OUTPUT}" DIRECTORY)
file(MAKE_DIRECTORY "${OUT_DIR}")
file(WRITE "${OUTPUT}" "${CONSOLE_CPP}")
