// main calls pthread_exit and its worker ends 50 ms later: glibc then ends the
// process, exit(0), as its last thread exits. The runtime's barrier thread must
// not keep it alive; the main-exit target runs this under a timeout.
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

static void *worker(void *arg) {
  usleep(50 * 1000);
  free(malloc(16));
  return NULL;
}

int main(void) {
  pthread_t t;
  free(malloc(16));
  pthread_create(&t, NULL, worker, NULL);
  pthread_exit(NULL);
}
