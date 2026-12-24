#pragma once

#include <string>

namespace Slic3r {

class MachineObject;
namespace GUI { class QDSDevice; }

MachineObject* qds_bridge_attach_device(const GUI::QDSDevice& dev);
void qds_bridge_sync_device(const GUI::QDSDevice& dev);
void qds_bridge_detach_device(const std::string& dev_id);
void qds_bridge_select_device(const std::string& dev_id);

} // namespace Slic3r
