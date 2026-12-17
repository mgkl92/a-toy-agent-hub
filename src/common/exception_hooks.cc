// Boost libraries are header-only here but still reference
// boost::throw_exception for programmer-error paths. Because the project is
// built with exceptions disabled (Google C++ style), we provide the required
// termination hooks and fail fast on programming errors.

#include <cstdio>
#include <cstdlib>
#include <exception>

#include <boost/throw_exception.hpp>

namespace boost {

void throw_exception(std::exception const& e) {  // NOLINT
  std::fprintf(stderr, "fatal: boost::throw_exception: %s\n", e.what());
  std::abort();
}

void throw_exception(std::exception const& e,
                     boost::source_location const& loc) {  // NOLINT
  const char* file = loc.file_name() != nullptr ? loc.file_name() : "<unknown>";
  std::fprintf(stderr, "fatal: boost::throw_exception at %s:%u: %s\n", file,
               static_cast<unsigned>(loc.line()), e.what());
  std::abort();
}

}  // namespace boost
