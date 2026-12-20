#ifndef VALHALLA_GEORGIA_OFFLINE_H_
#define VALHALLA_GEORGIA_OFFLINE_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct valhalla_georgia_worker valhalla_georgia_worker;
typedef struct {
  char code[64];
} valhalla_georgia_error;

enum valhalla_georgia_grant { VALHALLA_GEORGIA_TAXI_THROUGH = 1, VALHALLA_GEORGIA_TWO_WHEELS = 2 };

typedef int (*valhalla_georgia_verify)(const char* bytes, size_t size, void* context);
typedef int (*valhalla_georgia_cancelled)(void* context);

/* Return 1 from verify only for bytes pinned by the caller's trusted release manifest.
 * The input buffers, callback and context are borrowed for the duration of this call. */
valhalla_georgia_worker* valhalla_georgia_open(const char* bytes,
                                               size_t size,
                                               const char* generation,
                                               int allow_synthetic,
                                               valhalla_georgia_verify verify,
                                               void* context,
                                               valhalla_georgia_error* error);

/* Supply NUL-terminated pins from the trusted manifest at open. The verifier must check the
 * package bytes against that same manifest. All inputs are borrowed only until open returns. */
typedef struct {
  const char* package_sha256;
  const char* source_sha256;
  const char* layout;
} valhalla_georgia_traffic_release;

valhalla_georgia_worker*
valhalla_georgia_open_for_traffic(const char* bytes,
                                  size_t size,
                                  const char* generation,
                                  int allow_synthetic,
                                  valhalla_georgia_verify verify,
                                  void* context,
                                  const valhalla_georgia_traffic_release* release,
                                  valhalla_georgia_error* error);

/* Use one worker per thread. Forked workers retain the package after their parent closes. */
valhalla_georgia_worker* valhalla_georgia_fork(const valhalla_georgia_worker* parent,
                                               valhalla_georgia_error* error);

void valhalla_georgia_close(valhalla_georgia_worker* worker);

/* Optionally prepare one policy before forking. Returns 1 on success, 0 on failure.
 * A clear index can bound detours under new closures or delays for the same profile. */
int valhalla_georgia_prepare(valhalla_georgia_worker* worker,
                             const char* request,
                             size_t length,
                             unsigned grants,
                             valhalla_georgia_cancelled cancelled,
                             void* context,
                             valhalla_georgia_error* error);

/* Install a trusted complete replay on a worker opened for traffic.
 * A failed update leaves the old snapshot in place. */
int valhalla_georgia_set_traffic(valhalla_georgia_worker* worker,
                                 const char* bytes,
                                 size_t length,
                                 valhalla_georgia_cancelled cancelled,
                                 void* context,
                                 valhalla_georgia_error* error);

/* The answer belongs to this worker until its next query or close. On failure return NULL,
 * set size to zero and fill error when supplied. A nonzero cancellation callback stops search. */
const char* valhalla_georgia_route(valhalla_georgia_worker* worker,
                                   const char* request,
                                   size_t length,
                                   unsigned grants,
                                   valhalla_georgia_cancelled cancelled,
                                   void* context,
                                   size_t* size,
                                   valhalla_georgia_error* error);

#ifdef __cplusplus
}
#endif
#endif
