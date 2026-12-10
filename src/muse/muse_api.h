#pragma once
#include "muse_util.h"

// Muse account API (ported from muse-gadget-sdk linux/muse_api.py): VM lookup and device-token refresh.

#define MUSE_API_BASE "https://api.muse.ai"
#define MUSE_NOISE_HOST "hatch.metaaivm.com"

struct MuseVm {
  String vm_id, vm_name, vm_url, vm_token;
  bool is_default = false;
  String connect_id() const { return vm_id.length() ? vm_id : vm_name; }  // what the Noise upgrade names
};

// Servers a pairing may name; anything else is refused, as in the SDK.
bool muse_api_allowed(const String &url);
bool muse_noise_host_allowed(const String &host);
String muse_api_root(const String &api_url_v2);

// HTTP status of the VM lookup (0 = transport failure). Fills vms on 200.
int muse_fetch_vms(const String &access_token, const String &api_root, std::vector<MuseVm> &vms);

// Rotates the device token pair. Returns the HTTP status (200 = rotated, 401 = pairing gone, 0 = transport).
int muse_refresh_token(const String &refresh_token, const String &node_id, const String &api_root,
                       const String &sdk_token, String &new_access, String &new_refresh);

const MuseVm *muse_select_vm(const std::vector<MuseVm> &vms, const String &preferred);
