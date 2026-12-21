#ifndef VALHALLA_TYR_GEORGIA_H_
#define VALHALLA_TYR_GEORGIA_H_

#include "../georgia/graph.h"

#include <valhalla/baldr/graphreader.h>

namespace valhalla::tyr {
void validate_georgia_tiles(baldr::GraphReader& reader, georgia::detail::Graph& graph);
}
#endif
