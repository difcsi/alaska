// Defines a runtime function name: alaska-transform must refuse it with
// "the program defines 'alaska_hfree', which is a runtime function name".
#include <stdlib.h>

int alaska_hfree;

int main(void) {
  void *p = malloc(16);
  free(p);
  return alaska_hfree;
}
