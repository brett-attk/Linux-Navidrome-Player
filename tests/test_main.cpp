#include "minitest.hpp"

#include "util/log.hpp"

int main() {
  const int rc = radio::test::run_all();
  // Ensure no joinable log writer remains if a test logged without shutdown.
  radio::util::log_shutdown();
  return rc;
}
