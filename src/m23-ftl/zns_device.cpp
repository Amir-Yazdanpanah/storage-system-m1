/*
 * MIT License
Copyright (c) 2021 - current
Authors:  Animesh Trivedi
This code is part of the Storage System Course at VU Amsterdam
Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:
The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.
THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
 */
#include "zns_device.h"

#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>
#include <unistd.h>
#include <cstdlib>
#include <unordered_set>

namespace {

struct ftl_state {
    // Device information
    int fd;
    uint32_t nsid;

    // Device geometry
    uint32_t lba_size;
    uint64_t zone_size_lbas;
    uint64_t zone_capacity_lbas;
    uint64_t num_zones;
    uint32_t log_zones;
    uint32_t gc_wmark;
    uint64_t spare_zone;

    // Mapping tables
    std::unordered_map<uint64_t, uint64_t> page_map;
    std::vector<uint64_t> zone_map;
    std::vector<std::vector<uint64_t>> reverse_map;

    // Log management
    std::vector<uint64_t> log_wp;
    std::vector<uint64_t> data_wp;
    uint32_t active_log = 0;

    // Garbage collection thread management
    std::thread gc_thread;
    std::mutex gc_mutex;
    std::condition_variable gc_cv;

    bool stop_gc = false;
    int gc_error = 0;
    uint64_t gc_events = 0;
};

// for GC, we need to have the number of free log zones
// free log zones have their write pointer at 0
uint32_t count_free_log_zones(const ftl_state *state) {
    uint32_t count = 0;

    for (uint32_t i = 0; i < state->log_zones; i++) {
        if (state->log_wp[i] == 0)
            count++;
    }

    return count;
}

bool should_start_gc(const ftl_state *state) {

    if (count_free_log_zones(state) > state->gc_wmark)
        return false;

    for (uint32_t i = 0; i < state->log_zones; i++) {

        if (state->log_wp[i] == state->zone_capacity_lbas)
            return true;
    }

    return false;
}

std::unordered_set<uint64_t> get_valid_data_zones(
    const ftl_state *state,
    uint32_t log_zone)
{
    std::unordered_set<uint64_t> data_zones;

    for (uint64_t offset = 0;
         offset < state->log_wp[log_zone];
         offset++) {

        uint64_t logical_lpa =
            state->reverse_map[log_zone][offset];

        uint64_t physical_lba =
            log_zone * state->zone_size_lbas + offset;

        auto entry = state->page_map.find(logical_lpa);

        if (entry != state->page_map.end() &&
            entry->second == physical_lba) {

            uint64_t logical_zone =
                logical_lpa / state->zone_capacity_lbas;

            data_zones.insert(logical_zone);
        }
    }

    return data_zones;
}

int select_victim(const ftl_state *state) {

    int victim = -1;

    size_t min_cost =
        std::numeric_limits<size_t>::max();

    for (uint32_t i = 0; i < state->log_zones; i++) {

        if (state->log_wp[i] != state->zone_capacity_lbas)
            continue;

        size_t cost = get_valid_data_zones(state, i).size();

        if (cost < min_cost) {
            min_cost = cost;
            victim = i;
        }
    }

    return victim;
}

// main gc function
int merge_data_zone(ftl_state *state,
                    uint64_t logical_zone)
{
    uint64_t old_data_zone =
        state->zone_map[logical_zone];

    uint64_t new_data_zone =
        state->spare_zone;

    uint64_t first_lpa =
        logical_zone * state->zone_capacity_lbas;

    std::vector<uint8_t> buffer(state->lba_size);

    for (uint64_t offset = 0;
         offset < state->zone_capacity_lbas;
         offset++) {

        uint64_t logical_lpa = first_lpa + offset;

        auto entry = state->page_map.find(logical_lpa);

        uint64_t source_lba;
        bool written = true;

        if (entry != state->page_map.end()) {

            // Latest version is in a log zone
            source_lba = entry->second;

        } else {

            // Latest version is in the old data zone
            source_lba = old_data_zone + offset;

            if (offset >= state->data_wp[logical_zone])
                written = false;
        }

        // Read the latest page
        if (written) {
            int ret = nvme_read(
                state->fd,
                state->nsid,
                source_lba,
                0, 0, 0, 0, 0, 0,
                state->lba_size,
                buffer.data(),
                0,
                nullptr
            );

            if (ret != 0)
                return ret;

        } else {
            // Previously unwritten logical page
            std::memset(buffer.data(), 0, state->lba_size);
        }

        // Write the page sequentially into the spare zone
        int ret = nvme_write(
            state->fd,
            state->nsid,
            new_data_zone + offset,
            0, 0, 0, 0, 0, 0, 0,
            state->lba_size,
            buffer.data(),
            0,
            nullptr
        );

        if (ret != 0)
            return ret;
    }

    // Update zone-level mapping
    state->zone_map[logical_zone] = new_data_zone;

    state->data_wp[logical_zone] =
        state->zone_capacity_lbas;

    // Remove obsolete page-level mappings
    for (uint64_t offset = 0;
         offset < state->zone_capacity_lbas;
         offset++) {

        state->page_map.erase(first_lpa + offset);
    }

    // The old data zone becomes the next spare
    state->spare_zone = old_data_zone;

    // Reset the old data zone
    return nvme_zns_mgmt_send(
        state->fd,
        state->nsid,
        old_data_zone,
        false,
        NVME_ZNS_ZSA_RESET,
        0,
        nullptr
    );
}

int reclaim_log_zone(ftl_state *state,
                     uint32_t victim)
{
    if (victim >= state->log_zones)
        return -EINVAL;

    if (state->log_wp[victim] != state->zone_capacity_lbas)
        return -EINVAL;

    // Identify logical data zones requiring a merge
    auto data_zones = get_valid_data_zones(state, victim);

    // Merge each logical data zone
    for (uint64_t logical_zone : data_zones) {

        int ret = merge_data_zone(state, logical_zone);

        if (ret != 0)
            return ret;
    }

    // Safety check before resetting
    if (!get_valid_data_zones(state, victim).empty())
        return -EBUSY;

    // Reset the victim log zone
    uint64_t victim_lba =
        victim * state->zone_size_lbas;

    int ret = nvme_zns_mgmt_send(
        state->fd,
        state->nsid,
        victim_lba,
        false,
        NVME_ZNS_ZSA_RESET,
        0,
        nullptr
    );

    if (ret != 0)
        return ret;

    // Mark the log zone as free
    state->log_wp[victim] = 0;

    return 0;
}

void gc_worker(ftl_state *state)
{
    try {
        std::unique_lock<std::mutex> lock(state->gc_mutex);

        while (true) {

            // Sleep until GC is required
            state->gc_cv.wait(lock, [&]() {
                return state->stop_gc ||
                       should_start_gc(state);
            });

            if (state->stop_gc)
                return;

            // Select a victim
            int victim = select_victim(state);

            if (victim < 0)
                continue;

            // Reclaim the selected log zone
            int ret = reclaim_log_zone(state, victim);

            if (ret != 0) {
                state->gc_error = ret;
                state->gc_cv.notify_all();
                return;
            }

            state->gc_events++;

            // Notify waiting user threads
            state->gc_cv.notify_all();

            // Allow user I/O between victim reclamations
            lock.unlock();
            std::this_thread::yield();
            lock.lock();
        }

    } catch (const std::exception &) {

        std::lock_guard<std::mutex> lock(state->gc_mutex);

        state->gc_error = -EIO;
        state->gc_cv.notify_all();
    }
}


} // namespace

extern "C" {

int init_ss_zns_device(zdev_init_params *params, user_zns_device **my_dev) {
    if (my_dev == nullptr) return -EINVAL;
    *my_dev = nullptr;
    if (params == nullptr || params->name == nullptr || params->name[0] == '\0' ||
        params->log_zones < 3 || params->gc_wmark < 1 ||
        params->gc_wmark >= params->log_zones) {
        return -EINVAL;
    }
    if (!params->force_reset) return -EOPNOTSUPP; // Persistence is Milestone 5.
    const char *name = params->name;

    if (std::strncmp(name, "/dev/", 5) == 0)
        name += 5;

    int fd = nvme_open(name);
    if (fd < 0)
        return -errno;
    uint32_t nsid;
    int ret = nvme_get_nsid(fd, &nsid);
    if (ret != 0) {
        close(fd);
        return ret;
    }
    struct nvme_id_ns ns;
    ret = nvme_identify_ns(fd, nsid, &ns);
    if (ret != 0) {
        close(fd);
        return ret;
    }
    *my_dev = new (std::nothrow) user_zns_device{};
    if (*my_dev == nullptr) {
        close(fd);
        return -ENOMEM;
    }
    uint32_t lba_size = 1U << ns.lbaf[ns.flbas & 0xF].ds;
    (*my_dev)->lba_size_bytes = lba_size;
    (*my_dev)->tparams.zns_lba_size = lba_size;

    // retrice the geometry of the ZNS
    struct nvme_zns_id_ns zns_ns;
    ret = nvme_zns_identify_ns(fd, nsid, &zns_ns);
    if (ret != 0) {
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return ret;
    }

    // extract zone size
    uint64_t zone_size_lbas = le64_to_cpu(zns_ns.lbafe[ns.flbas & 0xF].zsze);
    uint64_t zone_size_bytes = zone_size_lbas * lba_size;

    const size_t report_size = sizeof(nvme_zone_report) +
                               sizeof(nvme_zns_desc);
    auto *report = static_cast<nvme_zone_report *>(calloc(1, report_size));

    if (report == nullptr) {
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return -ENOMEM;
    }

    ret = nvme_zns_mgmt_recv(
        fd,
        nsid,
        0,
        NVME_ZNS_ZRA_REPORT_ZONES,
        NVME_ZNS_ZRAS_REPORT_ALL,
        0,
        report_size,
        report
    );

    if (ret != 0) {
        free(report);
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return ret;
    }
    uint64_t num_zones = le64_to_cpu(report->nr_zones);
    uint64_t zone_capacity_lbas = le64_to_cpu(report->entries[0].zcap);

    free(report);
    if (num_zones <= static_cast<uint64_t>(params->log_zones) ||
        zone_capacity_lbas == 0 ||
        zone_capacity_lbas > zone_size_lbas ||
        num_zones > UINT32_MAX ||
        zone_capacity_lbas > UINT32_MAX / lba_size) {
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return -EINVAL;
    }

    uint64_t zone_capacity_bytes = zone_capacity_lbas * lba_size;
    (*my_dev)->tparams.zns_zone_capacity = zone_capacity_bytes;
    (*my_dev)->tparams.zns_num_zones = num_zones;
    (*my_dev)->capacity_bytes = (num_zones - params->log_zones) * zone_capacity_bytes;

    // do the zones reset
    ret = nvme_zns_mgmt_send(
        fd,
        nsid,
        0,
        true,
        NVME_ZNS_ZSA_RESET,
        0,
        nullptr
    );

    if (ret != 0) {
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return ret;
    }
    // Allocate the private FTL structure
    auto *state = new (std::nothrow) ftl_state{};

    if (state == nullptr) {
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return -ENOMEM;
    }

    // Initialize device information
    state->fd = fd;
    state->nsid = nsid;
    state->lba_size = lba_size;
    state->zone_size_lbas = zone_size_lbas;
    state->zone_capacity_lbas = zone_capacity_lbas;
    state->num_zones = num_zones;
    state->log_zones = params->log_zones - 1;
    state->spare_zone =
        state->log_zones * zone_size_lbas;
    state->gc_wmark = params->gc_wmark;
    // Initialize mapping tables and log management
    uint64_t num_data_zones =
        num_zones - params->log_zones;

    try {
        state->zone_map.resize(num_data_zones);

        for (uint64_t i = 0; i < num_data_zones; i++) {
            state->zone_map[i] =
                (i + params->log_zones) * zone_size_lbas;
        }

        state->log_wp.resize(params->log_zones, 0);
        state->data_wp.resize(num_data_zones, 0);
        state->reverse_map.resize(
            params->log_zones,
            std::vector<uint64_t>(zone_capacity_lbas, 0)
        );
    }
    catch (const std::bad_alloc &) {
        delete state;
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return -ENOMEM;
    }
    catch (const std::length_error &) {
        delete state;
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);
        return -EOVERFLOW;
    }

    state->active_log = 0;

    // Start the garbage collection thread
    try {
        state->gc_thread = std::thread(gc_worker, state);

    } catch (const std::system_error &) {

        delete state;
        delete *my_dev;
        *my_dev = nullptr;
        close(fd);

        return -EAGAIN;
    }

    // Connect the private structure
    (*my_dev)->_private = state;

    return 0;
}
}

int deinit_ss_zns_device(user_zns_device *my_dev)
{
    if (my_dev == nullptr || my_dev->_private == nullptr)
        return -EINVAL;

    auto *state = static_cast<ftl_state *>(my_dev->_private);

    // Signal the GC thread to terminate
    {
        std::lock_guard<std::mutex> lock(state->gc_mutex);

        state->stop_gc = true;
    }

    // Wake the GC thread if it is sleeping
    state->gc_cv.notify_all();

    // Wait until the GC thread terminates
    if (state->gc_thread.joinable())
        state->gc_thread.join();

    // Print garbage collection statistics
    std::printf(
        "[stosys-stats] GC reclaimed %llu log zones\n",
        static_cast<unsigned long long>(state->gc_events)
    );

    int gc_error = state->gc_error;

    close(state->fd);

    delete state;
    delete my_dev;

    return gc_error;
}

int zns_udevice_write(struct user_zns_device *my_dev, uint64_t address, void *buffer, uint32_t size){
    if (my_dev == nullptr || my_dev->_private == nullptr || buffer == nullptr)
        return -EINVAL;
    if (address % my_dev->lba_size_bytes != 0 ||
    size % my_dev->lba_size_bytes != 0)
    return -EINVAL;
    if (address > my_dev->capacity_bytes ||
    size > my_dev->capacity_bytes - address)
    return -EINVAL;

    // FTL state
    auto *state = static_cast<ftl_state *>(my_dev->_private);

    std::unique_lock<std::mutex> lock(state->gc_mutex);

    uint64_t first_lpa = address / state->lba_size;
    uint64_t num_pages = size / state->lba_size;
    bool full_zone_write =
        first_lpa % state->zone_capacity_lbas == 0 &&
        num_pages % state->zone_capacity_lbas == 0;

    bool use_data_zone = false;
    auto *bytes = static_cast<uint8_t *>(buffer);

    for (uint64_t i = 0; i < num_pages; i++) {

        uint64_t logical_lpa = first_lpa + i;

        uint64_t logical_zone =
            logical_lpa / state->zone_capacity_lbas;

        uint64_t page_offset =
            logical_lpa % state->zone_capacity_lbas;

        // Decide the destination at each zone boundary
        if (page_offset == 0) {
            use_data_zone =
                full_zone_write &&
                state->data_wp[logical_zone] == 0;
        }

        uint64_t physical_lba;

        if (use_data_zone) {

            // Direct write to the data zone
            physical_lba =
                state->zone_map[logical_zone] + page_offset;

        } else {

            state->gc_cv.notify_all();

            state->gc_cv.wait(lock, [&]() {

                if (state->stop_gc || state->gc_error != 0)
                    return true;

                uint64_t used =
                    state->log_wp[state->active_log];

                // Continue writing to a partially filled log zone
                if (used > 0 && used < state->zone_capacity_lbas)
                    return true;

                // Otherwise, wait until we can use a free log zone
                return count_free_log_zones(state) > 0 &&
                    !should_start_gc(state);
            });

            if (state->gc_error != 0)
                return state->gc_error;

            if (state->stop_gc)
                return -ESHUTDOWN;

            // Select a free zone if the current one is full
            if (state->log_wp[state->active_log] >=
                state->zone_capacity_lbas) {

                for (uint32_t j = 0; j < state->log_zones; j++) {

                    if (state->log_wp[j] == 0) {
                        state->active_log = j;
                        break;
                    }
                }
            }

            physical_lba =
                state->active_log * state->zone_size_lbas +
                state->log_wp[state->active_log];
        }

        // Write the current page
        void *page_buffer = bytes + i * state->lba_size;

        int ret = nvme_write(
            state->fd,
            state->nsid,
            physical_lba,
            0, 0, 0, 0, 0, 0, 0,
            state->lba_size,
            page_buffer,
            0,
            nullptr
        );

        if (ret != 0)
            return ret;

        // Update FTL metadata
        if (use_data_zone) {

            state->data_wp[logical_zone]++;
            state->page_map.erase(logical_lpa);

        } else {

            state->page_map[logical_lpa] = physical_lba;

            state->reverse_map[state->active_log]
                            [state->log_wp[state->active_log]]
                            = logical_lpa;

            state->log_wp[state->active_log]++;

            state->gc_cv.notify_all();
        }
        if (!use_data_zone ||
            page_offset + 1 == state->zone_capacity_lbas) {

            lock.unlock();
            std::this_thread::yield();
            lock.lock();
        }

        if (state->gc_error != 0)
            return state->gc_error;

        if (state->stop_gc)
            return -ESHUTDOWN;
    }

    return 0;
}

int zns_udevice_read(struct user_zns_device *my_dev, uint64_t address, void *buffer, uint32_t size){
    if (my_dev == nullptr ||
        my_dev->_private == nullptr ||
        buffer == nullptr ||
        my_dev->lba_size_bytes == 0)
        return -EINVAL;

    if (address % my_dev->lba_size_bytes != 0 ||
        size % my_dev->lba_size_bytes != 0)
        return -EINVAL;

    if (address > my_dev->capacity_bytes ||
        size > my_dev->capacity_bytes - address)
        return -EINVAL;

    auto *state = static_cast<ftl_state *>(my_dev->_private);

    std::lock_guard<std::mutex> lock(state->gc_mutex);

    if (state->gc_error != 0)
        return state->gc_error;

    uint64_t first_lpa = address / state->lba_size;
    uint64_t num_pages = size / state->lba_size;

    auto *bytes = static_cast<uint8_t *>(buffer);

    for (uint64_t i = 0; i < num_pages; i++) {

        uint64_t logical_lpa = first_lpa + i;
        uint64_t physical_lba;

        auto entry = state->page_map.find(logical_lpa);

        if (entry != state->page_map.end()) {

            physical_lba = entry->second;

        } else {

            uint64_t logical_zone =
                logical_lpa / state->zone_capacity_lbas;

            uint64_t page_offset =
                logical_lpa % state->zone_capacity_lbas;

            physical_lba =
                state->zone_map[logical_zone] + page_offset;
        }

        void *page_buffer = bytes + i * state->lba_size;

    int ret = nvme_read(
        state->fd,
        state->nsid,
        physical_lba,
        0, 0, 0, 0, 0, 0,
        state->lba_size,
        page_buffer,
        0,
        nullptr
    );

    if (ret != 0)
        return ret;
    }

    return 0;
}
