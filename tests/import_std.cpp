import std;
import cxxproc;

int main() {
    cxxproc::error error{std::make_error_code(std::errc::invalid_argument), "probe"};
    return error.message().starts_with("probe: ") ? 0 : 1;
}
