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

#include "Platform.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

namespace fs = std::filesystem;

namespace aidl::android::hardware::power::impl::rockchip {

namespace {

constexpr char kCpuFreqPath[] = "/sys/devices/system/cpu/cpufreq";
constexpr char kDevfreqPath[] = "/sys/class/devfreq";

// The frequencies listed in a sysfs file, ascending; empty when the file is
// missing or holds none.
std::vector<uint64_t> readFrequencies(const std::string& path) {
    std::string content;
    std::vector<uint64_t> frequencies;
    if (!::android::base::ReadFileToString(path, &content)) {
        return frequencies;
    }
    for (const std::string& word : ::android::base::Tokenize(content, " \n")) {
        uint64_t value;
        if (::android::base::ParseUint(word, &value)) {
            frequencies.push_back(value);
        }
    }
    std::sort(frequencies.begin(), frequencies.end());
    frequencies.erase(std::unique(frequencies.begin(), frequencies.end()),
                      frequencies.end());
    return frequencies;
}

// The frequency a sysfs file holds, 0 when it cannot be read.
uint64_t readFrequency(const std::string& path) {
    std::string content;
    uint64_t value = 0;
    if (!::android::base::ReadFileToString(path, &content) ||
        !::android::base::ParseUint(::android::base::Trim(content), &value)) {
        return 0;
    }
    return value;
}

bool writeFrequency(const std::string& path, uint64_t value) {
    return ::android::base::WriteStringToFile(std::to_string(value) + "\n", path);
}

// A domain is made from its sysfs files: the frequencies it lists as
// available (when it does), the files holding its limits and the limits it
// has.  Nothing is returned when the domain cannot be limited.
std::unique_ptr<FrequencyDomain> makeDomain(DomainKind kind, const std::string& name,
                                            const std::string& path,
                                            const std::string& availableFile,
                                            const std::string& minFile,
                                            const std::string& maxFile) {
    const std::string minPath = path + "/" + minFile;
    const std::string maxPath = path + "/" + maxFile;
    std::vector<uint64_t> frequencies = readFrequencies(path + "/" + availableFile);
    const uint64_t min = readFrequency(minPath);
    const uint64_t max = readFrequency(maxPath);
    if (frequencies.empty()) {
        if (min == 0 || max < min) {
            return nullptr;
        }
        frequencies = {min, max};
    }
    // Writing the limits back tells whether the domain can be limited at all.
    if (!writeFrequency(minPath, min) || !writeFrequency(maxPath, max)) {
        LOG(ERROR) << name << ": cannot set frequency limits";
        return nullptr;
    }
    return std::unique_ptr<FrequencyDomain>(new FrequencyDomain(
            kind, name, std::move(frequencies), minPath, maxPath, min, max));
}

}  // namespace

std::unique_ptr<FrequencyDomain> FrequencyDomain::fromCpuPolicy(const std::string& name,
                                                                const std::string& path) {
    return makeDomain(DomainKind::CPU, name, path, "scaling_available_frequencies",
                      "scaling_min_freq", "scaling_max_freq");
}

std::unique_ptr<FrequencyDomain> FrequencyDomain::fromDevfreq(const std::string& name,
                                                              const std::string& path) {
    return makeDomain(DomainKind::GPU, name, path, "available_frequencies", "min_freq",
                      "max_freq");
}

FrequencyDomain::FrequencyDomain(DomainKind kind, const std::string& name,
                                 std::vector<uint64_t> frequencies, const std::string& minPath,
                                 const std::string& maxPath, uint64_t min, uint64_t max)
    : kind_(kind),
      name_(name),
      frequencies_(std::move(frequencies)),
      minPath_(minPath),
      maxPath_(maxPath),
      min_(min),
      max_(max) {}

uint64_t FrequencyDomain::frequencyAt(double fraction) const {
    const double lowest = frequencies_.front();
    const double highest = frequencies_.back();
    const double target = lowest + std::clamp(fraction, 0.0, 1.0) * (highest - lowest);
    const auto it = std::lower_bound(frequencies_.begin(), frequencies_.end(), target,
                                     [](uint64_t frequency, double at) {
                                         return static_cast<double>(frequency) < at - 0.5;
                                     });
    return it == frequencies_.end() ? frequencies_.back() : *it;
}

bool FrequencyDomain::setLimits(uint64_t min, uint64_t max) {
    if (min > max) {
        min = max;
    }
    if (min == min_ && max == max_) {
        return true;
    }
    // The kernel refuses a minimum above the maximum and the other way round:
    // move the bound that widens the range first.
    const bool maxFirst = min > max_;
    if (maxFirst && !writeFrequency(maxPath_, max)) {
        return false;
    }
    if (min != min_ && !writeFrequency(minPath_, min)) {
        return false;
    }
    if (!maxFirst && max != max_ && !writeFrequency(maxPath_, max)) {
        return false;
    }
    min_ = min;
    max_ = max;
    return true;
}

void Platform::init() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!domains_.empty()) {
        return;
    }
    std::vector<std::unique_ptr<FrequencyDomain>> domains;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(kCpuFreqPath, error)) {
        const std::string name = entry.path().filename();
        if (name.starts_with("policy")) {
            if (auto domain = FrequencyDomain::fromCpuPolicy(name, entry.path())) {
                domains.push_back(std::move(domain));
            }
        }
    }
    error.clear();
    for (const auto& entry : fs::directory_iterator(kDevfreqPath, error)) {
        if (auto domain = FrequencyDomain::fromDevfreq(entry.path().filename(), entry.path())) {
            domains.push_back(std::move(domain));
        }
    }
    domains_ = std::move(domains);
}

bool Platform::has(DomainKind kind) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(domains_.begin(), domains_.end(),
                       [kind](const auto& domain) { return domain->kind() == kind; });
}

void Platform::setRequest(int source, DomainKind kind, Request request) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (source < 0 || source >= kSourceCount) {
        return;
    }
    requests_[static_cast<size_t>(kind)][source] = request;
    apply(kind);
}

void Platform::apply(DomainKind kind) {
    for (const auto& domain : domains_) {
        if (domain->kind() != kind) {
            continue;
        }
        uint64_t min = 0;
        uint64_t max = UINT64_MAX;
        for (const Request& request : requests_[static_cast<size_t>(kind)]) {
            min = std::max(min, domain->frequencyAt(request.min));
            max = std::min(max, domain->frequencyAt(request.max));
        }
        if (!domain->setLimits(min, max)) {
            LOG(ERROR) << domain->name() << ": cannot limit the frequency range";
        }
    }
}

}  // namespace aidl::android::hardware::power::impl::rockchip
