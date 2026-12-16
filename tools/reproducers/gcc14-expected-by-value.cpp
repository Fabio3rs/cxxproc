// Reproduces GCC 14.2's create_tmp_var ICE using the project's module artifacts.
// From a Ninja build directory configured with GCC 14 and CXXPROC_IMPORT_STD=OFF,
// build cxxproc_pty_tests first, then compile this file with the test's module map:
// g++-14 -O3 -std=c++23 -fmodules-ts -fmodule-mapper=CMakeFiles/cxxproc_pty_tests.dir/tests/pty_tests.cpp.o.modmap -c /path/to/gcc14-expected-by-value.cpp
#include <chrono>
import cxxproc.pty;

template<class T>
T unwrap(cxxproc::result<T> value) {
    return *value;
}

bool child_succeeded(cxxproc::terminal& terminal) {
    return unwrap(terminal.wait(std::chrono::milliseconds(1))).success();
}
