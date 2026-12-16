module;
#ifndef CXXPROC_IMPORT_STD
#include <expected>
#include <utility>
#endif

module cxxproc.pty;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif

namespace cxxproc {

result<terminal> spawn_pty(const command& cmd, const pty_options& options) {
    auto child = detail::terminal_access::spawn(cmd, {options.columns, options.rows, options.raw});
    if (!child) return std::unexpected(std::move(child.error()));
    return result<terminal>(std::in_place, terminal(std::move(*child)));
}

} // namespace cxxproc
