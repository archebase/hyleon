#include "hyleon/dag/observation.hpp"

namespace hyleon::dag {
namespace {

DagObservationSource*& SourceSlot() {
  static DagObservationSource* source = nullptr;
  return source;
}

}  // namespace

void SetDagObservationSource(DagObservationSource* source) { SourceSlot() = source; }

DagObservationSource* GetDagObservationSource() { return SourceSlot(); }

}  // namespace hyleon::dag
