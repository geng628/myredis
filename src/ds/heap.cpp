#include "ds/heap.hpp"

#include <cassert>

namespace {

size_t heap_parent(size_t i) {
    return (i + 1) / 2 - 1;
}

size_t heap_left(size_t i) {
    return i * 2 + 1;
}

size_t heap_right(size_t i) {
    return i * 2 + 2;
}

void heap_set_ref(const HeapItem &item, size_t pos) {
    if (item.ref) {
        *item.ref = pos;
    }
}

void heap_up(HeapItem *a, size_t pos) {
    HeapItem t = a[pos];
    while (pos > 0 && a[heap_parent(pos)].val > t.val) {
        const size_t parent = heap_parent(pos);
        a[pos] = a[parent];
        heap_set_ref(a[pos], pos);
        pos = parent;
    }
    a[pos] = t;
    heap_set_ref(a[pos], pos);
}

void heap_down(HeapItem *a, size_t pos, size_t len) {
    HeapItem t = a[pos];
    while (true) {
        const size_t l = heap_left(pos);
        const size_t r = heap_right(pos);
        size_t min_pos = pos;
        uint64_t min_val = t.val;
        if (l < len && a[l].val < min_val) {
            min_pos = l;
            min_val = a[l].val;
        }
        if (r < len && a[r].val < min_val) {
            min_pos = r;
        }
        if (min_pos == pos) {
            break;
        }
        a[pos] = a[min_pos];
        heap_set_ref(a[pos], pos);
        pos = min_pos;
    }
    a[pos] = t;
    heap_set_ref(a[pos], pos);
}

} // namespace

void heap_update(HeapItem *a, size_t pos, size_t len) {
    assert(pos < len);
    if (pos > 0 && a[heap_parent(pos)].val > a[pos].val) {
        heap_up(a, pos);
    } else {
        heap_down(a, pos, len);
    }
}

void heap_upsert(std::vector<HeapItem> &a, size_t pos, HeapItem item) {
    if (pos < a.size()) {
        a[pos] = item;
    } else {
        pos = a.size();
        a.push_back(item);
    }
    heap_update(a.data(), pos, a.size());
}

void heap_delete(std::vector<HeapItem> &a, size_t pos) {
    assert(pos < a.size());
    a[pos] = a.back();
    a.pop_back();
    if (pos < a.size()) {
        heap_update(a.data(), pos, a.size());
    }
}
