/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "camera-rockchip"
#include "IspCapture.h"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <linux/media.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace aidl::android::hardware::camera::rockchip {

namespace {

constexpr int kMaxMediaNodes = 8;
constexpr int kMaxVideoNodes = 32;

int Xioctl(int fd, unsigned long request, void* arg) {
    int ret;
    do {
        ret = ioctl(fd, request, arg);
    } while (ret == -1 && errno == EINTR);
    return ret;
}

// The /dev/videoN node of an entity: the nodes are numbered per type, not
// by their minor, so the one with the entity's device number is looked for.
std::string VideoNodeOf(const media_entity_desc& entity) {
    const dev_t number = makedev(entity.dev.major, entity.dev.minor);
    for (int i = 0; i < kMaxVideoNodes; i++) {
        const std::string path = "/dev/video" + std::to_string(i);
        struct stat st = {};
        if (stat(path.c_str(), &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == number) {
            return path;
        }
    }
    return std::string();
}

}  // namespace

bool FindIsp(int index, IspNodes* nodes) {
    if (nodes == nullptr) {
        return false;
    }
    *nodes = IspNodes();
    const std::string model = "rkisp" + std::to_string(index);
    for (int i = 0; i < kMaxMediaNodes; i++) {
        const std::string path = "/dev/media" + std::to_string(i);
        const int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        bool found = false;
        media_device_info info = {};
        if (Xioctl(fd, MEDIA_IOC_DEVICE_INFO, &info) == 0 &&
            strncmp(info.model, model.c_str(), sizeof(info.model)) == 0) {
            found = true;
            uint32_t id = 0;
            for (;;) {
                media_entity_desc desc = {};
                desc.id = id | MEDIA_ENT_ID_FLAG_NEXT;
                if (Xioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &desc) < 0) {
                    break;
                }
                if (strncmp(desc.name, "rkisp3_mainpath", sizeof(desc.name)) == 0) {
                    nodes->video_node = VideoNodeOf(desc);
                } else if (desc.type == MEDIA_ENT_T_V4L2_SUBDEV_SENSOR) {
                    // The sensor's entity: "ov8858 5-0036", "gc5035 5-0037".
                    nodes->sensor_name = desc.name;
                }
                id = desc.id;
            }
            nodes->media_node = path;
        }
        close(fd);
        if (found) {
            if (nodes->video_node.empty()) {
                ALOGE("camera: %s has no mainpath node", path.c_str());
                return false;
            }
            ALOGI("camera: %s: mainpath %s, sensor %s", path.c_str(),
                  nodes->video_node.c_str(), nodes->sensor_name.c_str());
            return true;
        }
    }
    return false;
}

}  // namespace aidl::android::hardware::camera::rockchip
