module cxxproc.iostream;

// Define the virtual destructors outside the interface so importers
// can call them without instantiating destruction of the stream state.
namespace cxxproc::detail {
input_buffer::~input_buffer() = default;
output_buffer::~output_buffer() = default;
}
namespace cxxproc {
pipe_istream::~pipe_istream() = default;
pipe_ostream::~pipe_ostream() = default;
}
