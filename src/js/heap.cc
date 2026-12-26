#include "js/heap.h"

#include <pthread.h>
#include <time.h>
#include <unicode/timezone.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "base/log.h"
#include "js/vm.h"

#if defined(__SANITIZE_ADDRESS__)
#define TWB_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TWB_ASAN 1
#endif
#endif
#ifdef TWB_ASAN
#include <sanitizer/asan_interface.h>
#define TWB_NO_ASAN __attribute__((no_sanitize("address")))
#else
#define ASAN_POISON_MEMORY_REGION(p, n) ((void)(p), (void)(n))
#define ASAN_UNPOISON_MEMORY_REGION(p, n) ((void)(p), (void)(n))
#define TWB_NO_ASAN
#endif

namespace twb::js {
namespace {

constexpr size_t kBlockSize = 64 * 1024;
constexpr size_t kMinThreshold = 32u << 20;
constexpr size_t kSizes[] = {32,  48,  64,  80,  96,  112, 128, 144, 160,  176,  192,  224,
                             256, 320, 384, 448, 512, 640, 768, 1024, 1536, 2048, 4096};
constexpr size_t kLargest = kSizes[std::size(kSizes) - 1];

size_t classOf(size_t size) {
  if (size <= 192) return size <= 32 ? 0 : (size + 15) / 16 - 2;
  return static_cast<size_t>(std::lower_bound(std::begin(kSizes), std::end(kSizes), size) - std::begin(kSizes));
}

}  // namespace

const Heap::Stack& Heap::stack() {
  static thread_local const Stack bounds = [] {
    pthread_attr_t attributes;
    void* low = nullptr;
    size_t size = 0;
    TWB_CHECK(pthread_getattr_np(pthread_self(), &attributes) == 0);
    pthread_attr_getstack(&attributes, &low, &size);
    pthread_attr_destroy(&attributes);
    return Stack{reinterpret_cast<uintptr_t>(low), reinterpret_cast<uintptr_t>(low) + size};
  }();
  return bounds;
}

void Heap::prepareForSandbox() {
  stack();
  defaultLimit();
  ::tzset();
  // ICU finds out itself, and then remembers it.
  delete icu::TimeZone::createDefault();
}

size_t Heap::defaultLimit() {
  // A quarter of the machine's memory, but not more than a page can need.
  static const size_t limit = [] {
    const long pages = ::sysconf(_SC_PHYS_PAGES), size = ::sysconf(_SC_PAGESIZE);
    const size_t memory = pages > 0 && size > 0 ? static_cast<size_t>(pages) * static_cast<size_t>(size) : 0;
    return std::clamp(memory / 4, size_t{256} << 20, size_t{1} << 30);
  }();
  return limit;
}

// The first word of a cell in use is its vtable pointer, which is never null.
struct Heap::FreeCell {
  uintptr_t zero;
  FreeCell* next;
};

struct Heap::Block {
  size_t cellSize;
  size_t count;
  char* cells() { return reinterpret_cast<char*>(this) + 64; }
  FreeCell* at(size_t i) { return reinterpret_cast<FreeCell*>(cells() + i * cellSize); }
};

// ---- ValueArray ----

void ValueArray::reserve(uint32_t capacity) {
  if (capacity <= capacity_) return;
  capacity = std::max({capacity, capacity_ + capacity_ / 2, 4u});
  auto* next = static_cast<Value*>(std::realloc(static_cast<void*>(data_), size_t{capacity} * sizeof(Value)));
  TWB_CHECK(next) << "out of memory";
  Heap::addExternal(static_cast<std::ptrdiff_t>((size_t{capacity} - capacity_) * sizeof(Value)));
  data_ = next;
  capacity_ = capacity;
}

void ValueArray::resize(uint32_t size, Value fill) {
  if (size > capacity_) reserve(size);
  for (uint32_t i = size_; i < size; ++i) data_[i] = fill;
  size_ = size;
  if (size_ == 0) release();
}

void ValueArray::insert(uint32_t at, uint32_t count, Value fill) {
  if (size_ + count > capacity_) reserve(size_ + count);
  std::move_backward(data_ + at, data_ + size_, data_ + size_ + count);
  std::fill_n(data_ + at, count, fill);
  size_ += count;
}

void ValueArray::erase(uint32_t at, uint32_t count) {
  std::move(data_ + at + count, data_ + size_, data_ + at);
  size_ -= count;
}

void ValueArray::release() {
  if (!data_) return;
  std::free(data_);
  Heap::addExternal(-static_cast<std::ptrdiff_t>(size_t{capacity_} * sizeof(Value)));
  data_ = nullptr;
  size_ = capacity_ = 0;
}

// ---- Tracer ----

void Tracer::visit(const Cell* c) {
  if (!c || c->isMarked_) return;
  auto* cell = const_cast<Cell*>(c);
  cell->isMarked_ = true;
  stack_.push_back(cell);
}

void Tracer::drain() {
  for (;;) {
    while (!stack_.empty()) {
      Cell* c = stack_.back();
      stack_.pop_back();
      c->trace(*this);
    }
    bool found = false;
    // Tracing adds to the list, so no iterators.
    for (size_t i = 0; i < ephemerons_.size(); ++i) found |= ephemerons_[i]->traceEphemerons(*this);
    if (!found) return;
  }
}

// ---- Heap ----

Heap::Heap(VM& vm) : vm_(vm), free_(std::size(kSizes), nullptr), threshold_(kMinThreshold) {}

Heap::~Heap() {
  isCollecting_ = true;
  for (const uintptr_t address : blocks_) {
    auto* block = reinterpret_cast<Block*>(address);
    for (size_t i = 0; i < block->count; ++i) {
      FreeCell* cell = block->at(i);
      if (cell->zero != 0) reinterpret_cast<Cell*>(cell)->~Cell();
    }
    ASAN_UNPOISON_MEMORY_REGION(block, kBlockSize);
    std::free(block);
  }
  for (const auto& [address, size] : large_) {
    reinterpret_cast<Cell*>(address)->~Cell();
    std::free(reinterpret_cast<void*>(address));
  }
}

void Heap::addBlock(size_t sizeClass) {
  auto* block = static_cast<Block*>(std::aligned_alloc(kBlockSize, kBlockSize));
  TWB_CHECK(block) << "out of memory";
  block->cellSize = kSizes[sizeClass];
  block->count = (kBlockSize - 64) / block->cellSize;
  for (size_t i = block->count; i-- > 0;) {
    FreeCell* cell = block->at(i);
    cell->zero = 0;
    cell->next = free_[sizeClass];
    free_[sizeClass] = cell;
    ASAN_POISON_MEMORY_REGION(cell + 1, block->cellSize - sizeof(FreeCell));
  }
  const auto address = reinterpret_cast<uintptr_t>(block);
  blocks_.insert(address);
  lowest_ = std::min(lowest_, address);
  highest_ = std::max(highest_, address + kBlockSize);
}

void* Heap::allocate(size_t size) {
  TWB_CHECK(!isCollecting_) << "allocation during garbage collection";
  if (stress_ != 0 && ++sinceStress_ >= stress_) {
    sinceStress_ = 0;
    collect();
  } else if (usedBytes() > threshold_) {
    collect();
  }
  ++cells_;
  if (size > kLargest) {
    // Kept as a multiple of the alignment, so that the end can be told.
    size = (size + 63) / 64 * 64;
    void* cell = std::aligned_alloc(64, size);
    TWB_CHECK(cell) << "out of memory";
    *static_cast<uintptr_t*>(cell) = 0;
    large_.emplace(reinterpret_cast<uintptr_t>(cell), size);
    used_ += size;
    return cell;
  }
  const size_t c = classOf(size);
  if (!free_[c]) addBlock(c);
  FreeCell* cell = free_[c];
  free_[c] = cell->next;
  ASAN_UNPOISON_MEMORY_REGION(cell, kSizes[c]);
  used_ += kSizes[c];
  return cell;
}

Cell* Heap::cellAt(uintptr_t address) const {
  if (address >= lowest_ && address < highest_) {
    const uintptr_t start = address & ~(kBlockSize - 1);
    if (blocks_.contains(start)) {
      auto* block = reinterpret_cast<Block*>(start);
      if (address < start + 64) return nullptr;
      const size_t i = (address - start - 64) / block->cellSize;
      if (i >= block->count) return nullptr;
      FreeCell* cell = block->at(i);
      return cell->zero != 0 ? reinterpret_cast<Cell*>(cell) : nullptr;
    }
  }
  if (large_.empty()) return nullptr;
  auto it = large_.upper_bound(address);
  if (it == large_.begin()) return nullptr;
  --it;
  if (address >= it->first + it->second) return nullptr;
  auto* cell = reinterpret_cast<FreeCell*>(it->first);
  return cell->zero != 0 ? reinterpret_cast<Cell*>(cell) : nullptr;
}

TWB_NO_ASAN void Heap::scan(Tracer& tracer, const uintptr_t* from, const uintptr_t* to) {
  for (const uintptr_t* p = from; p < to; ++p) {
    // The tag of a value comes off; pointers have no such bits.
    const uintptr_t address = *p & 0xFFFFFFFFFFFFull;
    if (address < 4096) continue;
    if (const Cell* c = cellAt(address)) tracer.visit(c);
  }
}

__attribute__((noinline)) TWB_NO_ASAN void Heap::markStack(Tracer& tracer) {
  // Puts the registers of the callers on the stack.
  __builtin_unwind_init();
  const auto here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
  // This frame itself, with the registers in it, lies below its address.
  uintptr_t marker = 0;
  const uintptr_t low = std::min(here, reinterpret_cast<uintptr_t>(&marker)) & ~uintptr_t{7};
  scan(tracer, reinterpret_cast<const uintptr_t*>(low - 256), reinterpret_cast<const uintptr_t*>(stack().high));
}

void Heap::collect() {
  if (isCollecting_) return;
  isCollecting_ = true;
  ++collections_;
  Tracer tracer(*this);
  vm_.traceRoots(tracer);
  for (ValueList* l = lists_; l; l = l->next_) tracer.visitAll(l->values_);
  for (HandleBase* h = handles_; h; h = h->next_) tracer.visit(h->value_);
  markStack(tracer);
  tracer.drain();
  for (size_t i = 0; i < tracer.weak_.size(); ++i) tracer.weak_[i]->afterMarking(*this);
  vm_.afterMarking();
  sweep();
  threshold_ = nextThreshold();
  isCollecting_ = false;
  // What is left is in use. The script may take a while to get to a place where
  // it looks at the limit by itself, so it is told.
  if (isOverLimit()) {
    TWB_LOG(Warning) << "a script uses too much memory and has been ended";
    vm_.terminate();
  }
}

size_t Heap::nextThreshold() const {
  const size_t used = usedBytes(), next = std::max(kMinThreshold, used * 2);
  // Not far beyond the limit, but neither a collection for every few cells when
  // the script stays just below it.
  return std::min(next, std::max(limit_, used + used / 8));
}

void Heap::setLimit(size_t bytes) {
  limit_ = bytes;
  threshold_ = nextThreshold();
}

bool Heap::hasRoomFor(size_t bytes) {
  const auto fits = [&] { return usedBytes() <= limit_ && bytes <= limit_ - usedBytes(); };
  if (fits()) return true;
  if (bytes > limit_) return false;
  collect();
  return fits();
}

void Heap::sweep() {
  std::fill(free_.begin(), free_.end(), nullptr);
  for (auto it = blocks_.begin(); it != blocks_.end();) {
    auto* block = reinterpret_cast<Block*>(*it);
    const size_t c = classOf(block->cellSize);
    FreeCell* const before = free_[c];
    size_t unused = 0;
    for (size_t i = 0; i < block->count; ++i) {
      FreeCell* free = block->at(i);
      if (free->zero != 0) {
        auto* cell = reinterpret_cast<Cell*>(free);
        if (std::exchange(cell->isMarked_, false)) continue;
        cell->~Cell();
        used_ -= block->cellSize;
        --cells_;
        ASAN_POISON_MEMORY_REGION(free + 1, block->cellSize - sizeof(FreeCell));
      }
      free->zero = 0;
      free->next = free_[c];
      free_[c] = free;
      ++unused;
    }
    if (unused == block->count) {
      free_[c] = before;
      ASAN_UNPOISON_MEMORY_REGION(block, kBlockSize);
      it = blocks_.erase(it);
      std::free(block);
    } else {
      ++it;
    }
  }
  for (auto it = large_.begin(); it != large_.end();) {
    auto* free = reinterpret_cast<FreeCell*>(it->first);
    auto* cell = reinterpret_cast<Cell*>(free);
    // Memory that has just been handed out is not a cell yet.
    if (free->zero == 0 || std::exchange(cell->isMarked_, false)) {
      ++it;
      continue;
    }
    cell->~Cell();
    std::free(cell);
    used_ -= it->second;
    --cells_;
    it = large_.erase(it);
  }
}

// ---- Roots for native code ----

ValueList::ValueList(VM& vm) : heap_(vm.heap()), next_(heap_.lists_) {
  if (next_) next_->previous_ = this;
  heap_.lists_ = this;
}
ValueList::~ValueList() {
  if (next_) next_->previous_ = previous_;
  (previous_ ? previous_->next_ : heap_.lists_) = next_;
}

HandleBase::HandleBase(VM& vm, Value v) : value_(v), heap_(vm.heap()), next_(heap_.handles_) {
  if (next_) next_->previous_ = this;
  heap_.handles_ = this;
}
HandleBase::~HandleBase() {
  if (next_) next_->previous_ = previous_;
  (previous_ ? previous_->next_ : heap_.handles_) = next_;
}

}  // namespace twb::js
