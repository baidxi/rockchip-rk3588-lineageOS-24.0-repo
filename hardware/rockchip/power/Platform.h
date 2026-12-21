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

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace aidl::android::hardware::power::impl::rockchip {

// The frequency domains of the SoC the policy deals with: the CPU clusters
// and what the kernel scales with devfreq, which is the GPU.
enum class DomainKind { CPU, GPU };

// What one source asks of the domains of one kind: the part of the frequency
// range of each domain to stay within while the source is active.  The
// default request leaves the range whole.
struct Request {
    double min = 0.0;
    double max = 1.0;
};

// One frequency domain of the SoC: a cpufreq policy or a devfreq device.
// Frequencies are in the unit of the sysfs files of the domain, kHz for
// cpufreq and Hz for devfreq.
class FrequencyDomain {
  public:
    static std::unique_ptr<FrequencyDomain> fromCpuPolicy(const std::string& name,
                                                          const std::string& path);
    static std::unique_ptr<FrequencyDomain> fromDevfreq(const std::string& name,
                                                        const std::string& path);

    DomainKind kind() const { return kind_; }
    const std::string& name() const { return name_; }

    // The lowest of the frequencies of the domain that is not below the given
    // fraction of the way from its lowest to its highest frequency.
    uint64_t frequencyAt(double fraction) const;

    // Keeps the domain within the two frequencies, both inclusive; a domain
    // whose minimum would exceed its maximum is kept at the maximum.
    bool setLimits(uint64_t min, uint64_t max);

    FrequencyDomain(DomainKind kind, const std::string& name,
                    std::vector<uint64_t> frequencies, const std::string& minPath,
                    const std::string& maxPath, uint64_t min, uint64_t max);

  private:
    const DomainKind kind_;
    const std::string name_;
    // Ascending, the frequencies the domain can be asked to run at.
    const std::vector<uint64_t> frequencies_;
    const std::string minPath_;
    const std::string maxPath_;
    // The limits the domain was last given, by this HAL or by the kernel.
    uint64_t min_;
    uint64_t max_;
};

// The frequency domains of the SoC and the requests made to them.  A domain
// runs in the narrowest range that satisfies every active source.
class Platform {
  public:
    // Sources are the interaction boost and, after it, the modes.
    static constexpr int kBoostSource = 0;
    static constexpr int kModeSourceBase = 1;
    static constexpr int kSourceCount = kModeSourceBase + 32;

    // Finds the domains of the SoC.  Called again until there are some: the
    // kernel may register them after the HAL has started.
    void init();

    bool has(DomainKind kind) const;

    // What a source asks of the domains while it is active; the default
    // request takes the source out.
    void setRequest(int source, DomainKind kind, Request request);

  private:
    void apply(DomainKind kind);  // with mutex_ held

    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<FrequencyDomain>> domains_;
    Request requests_[2][kSourceCount];
};

}  // namespace aidl::android::hardware::power::impl::rockchip
