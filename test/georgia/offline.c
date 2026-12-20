#include <valhalla/georgia/offline.h>

#include <string.h>

int main(void) {
  valhalla_georgia_error error;
  const char bytes[] = "{}";
  size_t n = 1;
  valhalla_georgia_worker* invalid = valhalla_georgia_open(bytes, 2, "test", 0, NULL, NULL, &error);
  if (invalid != NULL || strcmp(error.code, "invalid_survey") != 0)
    return 1;
  if (valhalla_georgia_fork(NULL, &error) ||
      valhalla_georgia_prepare(NULL, bytes, 2, 0, NULL, NULL, &error))
    return 2;
  if (valhalla_georgia_route(NULL, bytes, 2, 0, NULL, NULL, &n, &error) || n != 0 ||
      strcmp(error.code, "invalid_request") != 0)
    return 3;
  valhalla_georgia_close(NULL);
  return 0;
}
