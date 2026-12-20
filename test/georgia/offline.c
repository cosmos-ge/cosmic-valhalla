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
  if (valhalla_georgia_set_traffic(NULL, bytes, 2, NULL, NULL, &error) ||
      strcmp(error.code, "invalid_traffic") != 0)
    return 4;
  const valhalla_georgia_traffic_release incomplete = {NULL, NULL, NULL};
  if (valhalla_georgia_open_for_traffic(bytes, 2, "test", 0, NULL, NULL, &incomplete, &error) ||
      strcmp(error.code, "traffic_release_required") != 0)
    return 5;
  valhalla_georgia_close(NULL);
  return 0;
}
