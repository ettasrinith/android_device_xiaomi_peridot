/*
 * Copyright (C) 2024 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "SensorNotifierUtils"

#include "SensorNotifierUtils.h"

#include <android-base/logging.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

bool readBool(int fd) {
    char c;
    ssize_t rc;

    rc = lseek(fd, 0, SEEK_SET);
    if (rc < 0) {
        LOG(ERROR) << "failed to seek fd, err: " << errno;
        return false;
    }

    rc = read(fd, &c, sizeof(char));
    if (rc != 1) {
        LOG(ERROR) << "failed to read bool from fd, err: " << rc;
        return false;
    }

    return c != '0';
}

bool readStateEnabled(int fd) {
    char buf[64] = {0};

    if (lseek(fd, 0, SEEK_SET) < 0)
        return false;

    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n <= 0)
        return false;

    return strstr(buf, "enabled") != nullptr;
}

disp_event_resp* parseDispEvent(int fd) {
    disp_event header;
    ssize_t headerSize = read(fd, &header, sizeof(header));

    // The Xiaomi mi_display driver can signal POLLIN and then return zero
    // bytes (no pending event). Treat that as "no event", never as an error.
    if (headerSize == 0)
        return nullptr;

    if (headerSize < 0) {
        if (errno != EINTR && errno != EAGAIN)
            LOG(ERROR) << "failed to read display event header, err: " << errno;
        return nullptr;
    }

    if (headerSize < static_cast<ssize_t>(sizeof(header))) {
        LOG(WARNING) << "short display event header: " << headerSize;
        return nullptr;
    }

    if (header.length < sizeof(disp_event_resp) + 1 || header.length > 4096) {
        LOG(WARNING) << "invalid display event length: " << header.length;
        return nullptr;
    }

    auto* response = static_cast<disp_event_resp*>(malloc(header.length));
    if (response == nullptr) {
        LOG(ERROR) << "failed to allocate display event";
        return nullptr;
    }

    response->base = header;
    size_t dataLength = header.length - sizeof(header);
    if (dataLength != 0) {
        ssize_t dataSize = read(fd, response->data, dataLength);
        if (dataSize != static_cast<ssize_t>(dataLength)) {
            if (dataSize >= 0 || (errno != EINTR && errno != EAGAIN))
                LOG(WARNING) << "unexpected display event data size: " << dataSize;
            free(response);
            return nullptr;
        }
    }

    return response;
}
