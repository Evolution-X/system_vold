/*
 * SPDX-FileCopyrightText: Evolution X
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <string>

namespace android {
namespace vold {

/*
 * sdcardfs stored everything on emulated storage as AID_MEDIA_RW and worked
 * out the owner that apps saw at runtime. Once a device stops using sdcardfs,
 * the owners on disk are what counts, so files left over from it can no longer
 * be written by the apps or the MediaProvider.
 *
 * Gives those files the owners they would have had without sdcardfs. Runs in
 * the background, once per user. volumeRoot is the lower path of the user's
 * emulated storage, eg /data/media/0, which must be unlocked.
 */
void MigrateSdcardfsOwners(const std::string& volumeRoot, int userId);

}  // namespace vold
}  // namespace android
