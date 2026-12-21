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

/* Run a command with /vendor/lib64 overlaid by /data/local/tmp/ovl/upper, in
 * a mount namespace whose mounts stay private: the overlay is gone when the
 * command exits.  usage: nsrun CMD [ARG...] */
#define _GNU_SOURCE
#include <sched.h>
#include <sys/mount.h>
#include <unistd.h>
#include <stdio.h>

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    if (unshare(CLONE_NEWNS) != 0) { perror("unshare"); return 2; }
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) { perror("make private"); return 2; }
    if (mount("overlay", "/vendor/lib64", "overlay", 0,
              "lowerdir=/vendor/lib64,upperdir=/data/local/tmp/ovl/upper,workdir=/data/local/tmp/ovl/work") != 0) {
        perror("overlay");
        return 2;
    }
    execvp(argv[1], argv + 1);
    perror("execvp");
    return 2;
}
