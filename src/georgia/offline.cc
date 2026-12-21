#include <valhalla/georgia/offline.h>
#include <valhalla/georgia/router.h>

#include <cstdio>
#include <utility>

using valhalla::georgia::Error;
using valhalla::georgia::Router;

struct valhalla_georgia_worker {
  Router router;
  std::string response;
};

namespace {
template <class F> auto checked(valhalla_georgia_error* error, F&& run) noexcept -> decltype(run()) {
  if (error)
    error->code[0] = '\0';
  try {
    return run();
  } catch (const Error& e) {
    if (error)
      std::snprintf(error->code, sizeof(error->code), "%s", e.what());
  } catch (...) {
    if (error)
      std::snprintf(error->code, sizeof(error->code), "router_failed");
  }
  return {};
}

valhalla::georgia::Permissions permissions(unsigned grants) {
  if (grants & ~(VALHALLA_GEORGIA_TAXI_THROUGH | VALHALLA_GEORGIA_TWO_WHEELS))
    throw Error("invalid_request");
  return {(grants & VALHALLA_GEORGIA_TAXI_THROUGH) != 0, (grants & VALHALLA_GEORGIA_TWO_WHEELS) != 0};
}

valhalla::georgia::Interrupt interrupt(valhalla_georgia_cancelled cancelled, void* context) {
  if (!cancelled)
    return {};
  return [cancelled, context] {
    if (cancelled(context))
      throw Error("cancelled");
  };
}
} // namespace

valhalla_georgia_worker* valhalla_georgia_open(const char* bytes,
                                               size_t size,
                                               const char* generation,
                                               int allow_synthetic,
                                               valhalla_georgia_verify verify,
                                               void* context,
                                               valhalla_georgia_error* error) {
  return valhalla_georgia_open_for_traffic(bytes, size, generation, allow_synthetic, verify, context,
                                           nullptr, error);
}

valhalla_georgia_worker*
valhalla_georgia_open_for_traffic(const char* bytes,
                                  size_t size,
                                  const char* generation,
                                  int allow_synthetic,
                                  valhalla_georgia_verify verify,
                                  void* context,
                                  const valhalla_georgia_traffic_release* release,
                                  valhalla_georgia_error* error) {
  return checked(error, [&] {
    if (!bytes || !generation || (allow_synthetic != 0 && allow_synthetic != 1))
      throw Error("invalid_survey");
    valhalla::georgia::Settings settings{generation, allow_synthetic != 0};
    if (release) {
      if (!verify || !release->package_sha256 || !release->source_sha256 || !release->layout)
        throw Error("traffic_release_required");
      settings.traffic_release = {release->package_sha256, release->source_sha256, release->layout};
    }
    if (verify)
      settings.verify_package = [&](std::string_view input) {
        return verify(input.data(), input.size(), context) == 1;
      };
    return new valhalla_georgia_worker{Router({bytes, size}, settings), {}};
  });
}

valhalla_georgia_worker* valhalla_georgia_fork(const valhalla_georgia_worker* parent,
                                               valhalla_georgia_error* error) {
  return checked(error, [&] {
    if (!parent)
      throw Error("invalid_worker");
    return new valhalla_georgia_worker{parent->router.fork(), {}};
  });
}

void valhalla_georgia_close(valhalla_georgia_worker* worker) {
  delete worker;
}

int valhalla_georgia_prepare(valhalla_georgia_worker* worker,
                             const char* request,
                             size_t length,
                             unsigned grants,
                             valhalla_georgia_cancelled cancelled,
                             void* context,
                             valhalla_georgia_error* error) {
  return checked(error, [&] {
    if (!worker || !request)
      throw Error("invalid_request");
    worker->router.prepare({request, length}, permissions(grants), interrupt(cancelled, context));
    return 1;
  });
}

int valhalla_georgia_set_traffic(valhalla_georgia_worker* worker,
                                 const char* bytes,
                                 size_t length,
                                 valhalla_georgia_cancelled cancelled,
                                 void* context,
                                 valhalla_georgia_error* error) {
  return checked(error, [&] {
    if (!worker || !bytes)
      throw Error("invalid_traffic");
    worker->router.set_traffic({bytes, length}, interrupt(cancelled, context));
    return 1;
  });
}

const char* valhalla_georgia_route(valhalla_georgia_worker* worker,
                                   const char* request,
                                   size_t length,
                                   unsigned grants,
                                   valhalla_georgia_cancelled cancelled,
                                   void* context,
                                   size_t* size,
                                   valhalla_georgia_error* error) {
  if (size)
    *size = 0;
  return checked(error, [&] {
    if (!worker || !request || !size)
      throw Error("invalid_request");
    worker->response =
        worker->router.route({request, length}, permissions(grants), interrupt(cancelled, context));
    *size = worker->response.size();
    return worker->response.c_str();
  });
}
