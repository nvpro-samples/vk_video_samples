/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * vkva-import-cache-test: the backend's import cache and image pool of destroyed linear imports
 * (VkVaLruCache.h), device-free. Their entries here count their frees, as the backend's free an import or an
 * image:
 *   1. a parked entry is taken back by an equal key, once, and the take frees nothing;
 *   2. an import key that differs in any one field (the dma-buf's st_dev or st_ino, data_size, either plane's
 *      offset or pitch, the fourcc, the VA size) misses, and so does an image key that differs in any one
 *      field (format, extent, usage, modifier, sharing);
 *   3. a cache of capacity 8 holds the 8 most recently parked entries: the 9th park frees the oldest;
 *      a take makes room, and parking a taken entry again makes it the newest;
 *   4. one key parked twice holds two entries, taken newest first;
 *   5. Chromium's patterns: 5 buffers in rotation hit every import after the first 5; 60 buffers in strict
 *      rotation never hit an import cache of 8, and hit an image pool of 4 at every import after the first,
 *      since every buffer's image has the same shape;
 *   6. closing the cache frees every entry, and a closed cache frees what it is given; opened again it
 *      keeps entries; Clear frees every entry and leaves it open;
 *   7. a cache of capacity 0 keeps nothing;
 *   8. parks and takes from 8 threads: every entry is freed exactly once, at a take's owner or a release;
 *   9. the hit, miss and eviction counts.
 */

#if VA_API_SUPPORT

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "VkVaLruCache.h"

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

std::atomic<int> g_frees{0};

// An entry that counts its free; a moved-from entry holds nothing.
struct Entry {
    int value = 0;
    Entry() = default;
    explicit Entry(int v) : value(v) {}
    Entry(Entry&& other) noexcept : value(std::exchange(other.value, 0)) {}
    Entry& operator=(Entry&& other) noexcept {
        if (this != &other) {
            Free();
            value = std::exchange(other.value, 0);
        }
        return *this;
    }
    ~Entry() { Free(); }
    void Free() {
        if (value != 0) {
            g_frees++;
            value = 0;
        }
    }
};

using Cache = VkVaLruCache<VkVaLinearImportKey, Entry>;
using Pool = VkVaLruCache<VkVaSurfaceImageKey, Entry>;

// A 1920x1080 NV12 buffer as Chromium's encoder imports it.
VkVaLinearImportKey Key(uint64_t inode) {
    VkVaLinearImportKey key;
    key.device = 13;
    key.inode = inode;
    key.dataSize = 1920 * 1080 * 3 / 2;
    key.offsets[0] = 0;
    key.offsets[1] = 1920 * 1080;
    key.pitches[0] = 1920;
    key.pitches[1] = 1920;
    key.fourcc = 0x3231564e;  // NV12
    key.width = 1920;
    key.height = 1080;
    return key;
}

// The 1920x1088 NV12 image of such an import.
VkVaSurfaceImageKey ImageKey() {
    VkVaSurfaceImageKey key;
    key.format = 1000156003;  // VK_FORMAT_G8_B8R8_2PLANE_420_UNORM
    key.extentWidth = 1920;
    key.extentHeight = 1088;
    key.usage = 0x8004;
    key.drmFormatModifier = 0x300000000606014ull;
    key.familyCount = 2;
    key.families[0] = 3;
    key.families[1] = 4;
    return key;
}

void ParkAndTake() {
    Cache cache(8);
    g_frees = 0;
    Check(cache.Park(Key(1), Entry(101)).empty(), "1: a park into an open cache frees nothing");
    Entry taken;
    Check(cache.Take(Key(1), &taken) && (taken.value == 101), "1: an equal key takes the entry back");
    Check(!cache.Take(Key(1), &taken), "1: an entry is taken once");
    Check(taken.value == 101, "1: a miss leaves the entry it is given");
    Check(g_frees == 0, "1: a take frees nothing");
    Check(cache.Size() == 0, "1: the cache is empty after the take");
}

void Mismatches() {
    using Change = void (*)(VkVaLinearImportKey&);
    const std::pair<const char*, Change> changes[] = {
        {"st_dev", [](VkVaLinearImportKey& k) { k.device++; }},
        {"st_ino", [](VkVaLinearImportKey& k) { k.inode++; }},
        {"data_size", [](VkVaLinearImportKey& k) { k.dataSize += 4096; }},
        {"offset 0", [](VkVaLinearImportKey& k) { k.offsets[0] += 64; }},
        {"offset 1", [](VkVaLinearImportKey& k) { k.offsets[1] += 64; }},
        {"pitch 0", [](VkVaLinearImportKey& k) { k.pitches[0] += 64; }},
        {"pitch 1", [](VkVaLinearImportKey& k) { k.pitches[1] += 64; }},
        {"fourcc", [](VkVaLinearImportKey& k) { k.fourcc = 0x30313050; }},
        {"width", [](VkVaLinearImportKey& k) { k.width -= 2; }},
        {"height", [](VkVaLinearImportKey& k) { k.height -= 2; }},
    };
    for (const auto& [name, change] : changes) {
        Cache cache(8);
        cache.Park(Key(1), Entry(1));
        VkVaLinearImportKey other = Key(1);
        change(other);
        Entry taken;
        Check(!cache.Take(other, &taken), std::string("2: a key with another ") + name + " misses");
        Check(cache.Size() == 1, std::string("2: a miss on ") + name + " keeps the entry");
        Check(cache.Take(Key(1), &taken), std::string("2: the entry still hits after a miss on ") + name);
    }
    using ImageChange = void (*)(VkVaSurfaceImageKey&);
    const std::pair<const char*, ImageChange> imageChanges[] = {
        {"format", [](VkVaSurfaceImageKey& k) { k.format++; }},
        {"extent width", [](VkVaSurfaceImageKey& k) { k.extentWidth += 16; }},
        {"extent height", [](VkVaSurfaceImageKey& k) { k.extentHeight += 16; }},
        {"usage", [](VkVaSurfaceImageKey& k) { k.usage &= ~0x8000u; }},
        {"export handles", [](VkVaSurfaceImageKey& k) { k.exportHandleTypes++; }},
        {"modifier", [](VkVaSurfaceImageKey& k) { k.drmFormatModifier = 0; }},
        {"family count", [](VkVaSurfaceImageKey& k) { k.familyCount = 0; }},
        {"family 0", [](VkVaSurfaceImageKey& k) { k.families[0]++; }},
        {"family 1", [](VkVaSurfaceImageKey& k) { k.families[1]++; }},
    };
    for (const auto& [name, change] : imageChanges) {
        Pool pool(4);
        pool.Park(ImageKey(), Entry(1));
        VkVaSurfaceImageKey other = ImageKey();
        change(other);
        Entry taken;
        Check(!pool.Take(other, &taken), std::string("2: an image key with another ") + name + " misses");
        Check(pool.Take(ImageKey(), &taken), std::string("2: the image still hits after a miss on ") + name);
    }
}

void Lru() {
    g_frees = 0;
    Cache cache(8);
    for (int i = 1; i <= 8; i++) {
        Check(cache.Park(Key(i), Entry(i)).empty(), "3: 8 parks fit a cache of 8");
    }
    {
        std::vector<Entry> released = cache.Park(Key(9), Entry(9));
        Check((released.size() == 1) && (released[0].value == 1), "3: the 9th park releases the oldest");
    }
    Check(g_frees == 1, "3: the released entry is freed by its holder");
    Entry taken;
    Check(!cache.Take(Key(1), &taken), "3: the evicted key misses");
    Check(cache.Take(Key(2), &taken) && (taken.value == 2), "3: the second oldest is still kept");
    Check(cache.Park(Key(10), Entry(10)).empty(), "3: a take makes room for a park");
    // Key 2 parked again is the newest: the next eviction is key 3.
    Check(cache.Park(Key(2), std::move(taken)).size() == 1, "3: parking key 2 again evicts one");
    Check(!cache.Take(Key(3), &taken), "3: key 3 was the least recently parked");
    Check(cache.Take(Key(2), &taken) && (taken.value == 2), "3: key 2 parked again is kept");
    Check(cache.Size() == 7, "3: 7 entries remain");
}

void DuplicateKeys() {
    Cache cache(8);
    cache.Park(Key(5), Entry(51));
    cache.Park(Key(5), Entry(52));
    Entry a;
    Entry b;
    Check(cache.Take(Key(5), &a) && (a.value == 52), "4: the newest of a key is taken first");
    Check(cache.Take(Key(5), &b) && (b.value == 51), "4: then the older");
    Check(!cache.Take(Key(5), &b), "4: then none");
}

// Each frame imports buffer (frame % buffers): its import from the import cache and its image from the image
// pool, each a new entry on a miss, and parks both after the encode. Returns the hits of each.
std::pair<uint64_t, uint64_t> Hits(size_t capacity, size_t poolCapacity, int buffers, int frames) {
    Cache cache(capacity);
    Pool pool(poolCapacity);
    for (int frame = 0; frame < frames; frame++) {
        const uint64_t inode = 1000 + static_cast<uint64_t>(frame % buffers);
        Entry import;
        if (!cache.Take(Key(inode), &import)) {
            import = Entry(static_cast<int>(inode));
        }
        Entry image;
        if (!pool.Take(ImageKey(), &image)) {
            image = Entry(frame + 1);
        }
        cache.Park(Key(inode), std::move(import));
        pool.Park(ImageKey(), std::move(image));
    }
    return {cache.Statistics().hits, pool.Statistics().hits};
}

void ChromiumPatterns() {
    Check(Hits(8, 4, 5, 100) == std::make_pair<uint64_t, uint64_t>(95, 99),
          "5: 5 buffers in rotation: every import after the first 5 hits, every image after the first");
    Check(Hits(8, 4, 60, 600) == std::make_pair<uint64_t, uint64_t>(0, 599),
          "5: 60 buffers in strict rotation never hit an import cache of 8; the image pool hits after the first");
    Check(Hits(64, 4, 60, 600).first == 540, "5: 60 buffers hit an import cache of 64 after the first 60");
}

void OpenAndClose() {
    g_frees = 0;
    Cache cache(8);
    cache.Park(Key(1), Entry(1));
    cache.Park(Key(2), Entry(2));
    {
        std::vector<Entry> released = cache.SetOpen(false);
        Check(released.size() == 2, "6: closing returns every entry");
    }
    Check(g_frees == 2, "6: the entries closing returns are freed");
    {
        std::vector<Entry> released = cache.Park(Key(3), Entry(3));
        Check((released.size() == 1) && (released[0].value == 3), "6: a closed cache returns what it is given");
    }
    Entry taken;
    Check(!cache.Take(Key(3), &taken) && (cache.Size() == 0), "6: a closed cache keeps nothing");
    Check(cache.SetOpen(true).empty(), "6: opening returns nothing");
    Check(cache.Park(Key(4), Entry(4)).empty() && (cache.Size() == 1), "6: an opened cache keeps entries");
    Check(cache.Clear().size() == 1, "6: Clear returns every entry");
    Check(cache.Park(Key(5), Entry(5)).empty(), "6: Clear leaves the cache open");
}

void ZeroCapacity() {
    Cache cache(0);
    Check(cache.Park(Key(1), Entry(1)).size() == 1, "7: a cache of 0 returns what it is given");
    Check(cache.Size() == 0, "7: a cache of 0 keeps nothing");
}

void Threads() {
    g_frees = 0;
    std::atomic<int> made{0};
    {
        Cache cache(8);
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; t++) {
            threads.emplace_back([&cache, &made, t]() {
                for (int i = 0; i < 2000; i++) {
                    const uint64_t inode = static_cast<uint64_t>((t * 7 + i) % 12);
                    Entry entry;
                    if (!cache.Take(Key(inode), &entry)) {
                        entry = Entry(1 + made++);
                    }
                    cache.Park(Key(inode), std::move(entry));
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        Check(cache.Size() == 8, "8: the cache is full after the threads");
        cache.SetOpen(false);
    }
    Check(g_frees == made,
          "8: every entry made is freed exactly once (" + std::to_string(g_frees) + " of " + std::to_string(made.load()) + ")");
}

void Statistics() {
    Cache cache(2);
    Entry taken;
    cache.Take(Key(1), &taken);
    cache.Park(Key(1), Entry(1));
    cache.Take(Key(1), &taken);
    cache.Park(Key(1), std::move(taken));
    cache.Park(Key(2), Entry(2));
    cache.Park(Key(3), Entry(3));
    const Cache::Counts counts = cache.Statistics();
    Check((counts.hits == 1) && (counts.misses == 1) && (counts.evictions == 1), "9: 1 hit, 1 miss, 1 eviction");
}

}  // namespace

int main() {
    ParkAndTake();
    Mismatches();
    Lru();
    DuplicateKeys();
    ChromiumPatterns();
    OpenAndClose();
    ZeroCapacity();
    Threads();
    Statistics();
    if (g_failures != 0) {
        fprintf(stderr, "vkva-import-cache-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-import-cache-test: all checks passed\n");
    return 0;
}

#else

int main() { return 0; }

#endif  // VA_API_SUPPORT
