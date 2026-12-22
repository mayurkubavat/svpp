/* Test-only shared library whose constructor creates a marker file if dlopen'd. */
#include <stdio.h>
#include <stdlib.h>

#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void svpp_untrusted_ctor_marker(void) {
  const char* marker_path = getenv("SVPP_UNTRUSTED_CTOR_MARKER");
  if (marker_path != NULL && marker_path[0] != '\0') {
    FILE* f = fopen(marker_path, "wb");
    if (f != NULL) {
      fputs("RCE_TRIGGERED", f);
      fclose(f);
    }
  }
}
#endif

int svpp_untrusted_dummy_fn(void) {
  return 42;
}
