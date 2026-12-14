#pragma once
#include "meshboost/MeshBoost.h"

#if !MESHTASTIC_EXCLUDE_MESHBOOST

#include "SinglePortModule.h"

namespace meshboost
{

// Answers MeshBoost status/control requests from the locally connected API client (e.g. a cyberdeck on USB).
// See ApiProtocol.h for the wire format.
class MeshBoostModule : public SinglePortModule
{
  public:
    MeshBoostModule();

  protected:
    ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override;
};

extern MeshBoostModule *meshBoostModule;

} // namespace meshboost

#endif
