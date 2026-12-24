#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_set>
#include <utility>
#include <vector>

#include "js/value.h"

namespace twb::js {

class Heap;

// Finds what is reachable.
class Tracer {
 public:
  explicit Tracer(Heap& heap) : heap_(heap) {}
  void visit(const Cell* c);
  void visit(Value v) {
    if (v.isCell()) visit(v.asCell());
  }
  template <typename Range> void visitAll(const Range& range) {
    for (const auto& v : range) visit(v);
  }
  bool isMarked(const Cell* c) const;
  // Calls the cell's afterMarking() once it is known what is alive.
  void visitLater(Cell* c) { weak_.push_back(c); }
  // Calls the cell's traceEphemerons() until there is nothing new.
  void addEphemerons(Cell* c) { ephemerons_.push_back(c); }

 private:
  friend class Heap;
  void drain();
  Heap& heap_;
  std::vector<Cell*> stack_;
  std::vector<Cell*> weak_, ephemerons_;
};

enum class CellKind : uint8_t { String, Symbol, BigInt, Object, Shape, Accessor, Environment, Other };

// Something that is garbage collected. Created with Heap::make() only.
// Constructors must not create other cells.
class Cell {
 public:
  virtual ~Cell() = default;
  Cell(const Cell&) = delete;
  Cell& operator=(const Cell&) = delete;

  // Visits every cell that this one keeps alive.
  virtual void trace(Tracer&) {}
  virtual void afterMarking(Heap&) {}
  // Returns whether it visited anything.
  virtual bool traceEphemerons(Tracer&) { return false; }

  CellKind kind() const { return kind_; }

 protected:
  explicit Cell(CellKind kind) : kind_(kind) {}

  const CellKind kind_;
  uint8_t class_ = 0;  // for objects: their ObjectClass
  uint8_t flags_ = 0;  // for the subclass

 private:
  friend class Heap;
  friend class Tracer;
  bool isMarked_ = false;
};

inline bool Tracer::isMarked(const Cell* c) const { return c->isMarked_; }

// A growing array of values within a cell. Its size counts for when to collect.
class ValueArray {
 public:
  ValueArray() = default;
  ~ValueArray() { release(); }
  ValueArray(const ValueArray&) = delete;
  ValueArray& operator=(const ValueArray&) = delete;
  ValueArray(ValueArray&& o) noexcept { swap(o); }
  ValueArray& operator=(ValueArray&& o) noexcept {
    swap(o);
    return *this;
  }

  uint32_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  uint32_t capacity() const { return capacity_; }
  Value& operator[](size_t i) { return data_[i]; }
  const Value& operator[](size_t i) const { return data_[i]; }
  Value* begin() { return data_; }
  Value* end() { return data_ + size_; }
  const Value* begin() const { return data_; }
  const Value* end() const { return data_ + size_; }
  Value& back() { return data_[size_ - 1]; }
  void push(Value v) {
    if (size_ == capacity_) reserve(size_ + 1);
    data_[size_++] = v;
  }
  void resize(uint32_t size, Value fill = {});
  void reserve(uint32_t capacity);
  void insert(uint32_t at, uint32_t count, Value fill);
  void erase(uint32_t at, uint32_t count);
  void clear() { release(); }

 private:
  void release();
  void swap(ValueArray& o) {
    std::swap(data_, o.data_);
    std::swap(size_, o.size_);
    std::swap(capacity_, o.capacity_);
  }
  Value* data_ = nullptr;
  uint32_t size_ = 0, capacity_ = 0;
};

// A mark-and-sweep collector. What cells refer to is known exactly. The native
// stack is searched for anything that looks like a pointer to a cell, so native
// code may keep cells and values in local variables and arguments. In memory from
// malloc(), as in a std::vector, they would not be found: use ValueList or Handle.
class Heap {
 public:
  // Asks the system for all that scripts on this thread will need to know from
  // it: where the stack is, the time zone, and how much memory there is. For
  // processes that are about to lose the right to ask.
  static void prepareForSandbox();
  // Of this thread, as addresses.
  struct Stack {
    uintptr_t low = 0, high = 0;
  };
  static const Stack& stack();

  // `traceRoots` visits what the owner needs.
  explicit Heap(VM& vm);
  ~Heap();
  Heap(const Heap&) = delete;
  Heap& operator=(const Heap&) = delete;

  template <typename T, typename... Args>
  T* make(Args&&... args) {
    return new (allocate(sizeof(T))) T(std::forward<Args>(args)...);
  }
  // With this many bytes after the object itself.
  template <typename T, typename... Args>
  T* makeSized(size_t extra, Args&&... args) {
    return new (allocate(sizeof(T) + extra)) T(std::forward<Args>(args)...);
  }

  void collect();
  bool isMarked(const Cell* c) const { return c->isMarked_; }

  // Collects before every nth allocation, to find mistakes. 0: only when needed.
  void setStress(uint32_t interval) { stress_ = interval; }
  // Memory used by cells outside of the heap.
  static void addExternal(std::ptrdiff_t bytes) { external_ += bytes; }
  size_t usedBytes() const { return used_ + static_cast<size_t>(external_ > 0 ? external_ : 0); }
  // Beyond this the script has to end; see VM::checkLimits().
  void setLimit(size_t bytes);
  bool isOverLimit() const { return usedBytes() > limit_; }
  // Whether this much more fits, after a collection if need be. For native code
  // that is about to take a lot at once.
  bool hasRoomFor(size_t bytes);
  // A limit for a page on this machine.
  static size_t defaultLimit();
  size_t cellCount() const { return cells_; }
  size_t collections() const { return collections_; }

 private:
  friend class Tracer;
  friend class ValueList;
  friend class HandleBase;
  struct Block;
  struct FreeCell;

  void* allocate(size_t size);
  void addBlock(size_t sizeClass);
  void markStack(Tracer& tracer);
  void scan(Tracer& tracer, const uintptr_t* from, const uintptr_t* to);
  Cell* cellAt(uintptr_t address) const;
  void sweep();
  size_t nextThreshold() const;

  static inline thread_local std::ptrdiff_t external_ = 0;

  VM& vm_;
  std::vector<FreeCell*> free_;  // by size class
  std::unordered_set<uintptr_t> blocks_;
  uintptr_t lowest_ = UINTPTR_MAX, highest_ = 0;
  std::map<uintptr_t, size_t> large_;  // with their sizes
  size_t used_ = 0, cells_ = 0;
  size_t threshold_;
  size_t limit_ = size_t{2} << 30;
  uint32_t stress_ = 0, sinceStress_ = 0;
  size_t collections_ = 0;
  bool isCollecting_ = false;
  class ValueList* lists_ = nullptr;
  class HandleBase* handles_ = nullptr;
};

// Values that stay alive, for native code.
class ValueList {
 public:
  explicit ValueList(VM& vm);
  ~ValueList();
  ValueList(const ValueList&) = delete;
  ValueList& operator=(const ValueList&) = delete;

  void push(Value v) { values_.push_back(v); }
  Value pop() {
    const Value v = values_.back();
    values_.pop_back();
    return v;
  }
  size_t size() const { return values_.size(); }
  bool empty() const { return values_.empty(); }
  Value& operator[](size_t i) { return values_[i]; }
  const Value& operator[](size_t i) const { return values_[i]; }
  Value* data() { return values_.data(); }
  auto begin() { return values_.begin(); }
  auto end() { return values_.end(); }
  auto begin() const { return values_.begin(); }
  auto end() const { return values_.end(); }
  void resize(size_t n) { values_.resize(n); }
  void clear() { values_.clear(); }
  std::vector<Value>& vector() { return values_; }

 private:
  friend class Heap;
  std::vector<Value> values_;
  Heap& heap_;
  ValueList *next_, *previous_ = nullptr;
};

class HandleBase {
 protected:
  explicit HandleBase(VM& vm, Value v);
  ~HandleBase();
  HandleBase(const HandleBase&) = delete;
  HandleBase& operator=(const HandleBase&) = delete;
  Value value_;

 private:
  friend class Heap;
  Heap& heap_;
  HandleBase *next_, *previous_ = nullptr;
};

// Keeps one cell alive, from anywhere.
template <typename T>
class Handle : public HandleBase {
 public:
  Handle(VM& vm, T* cell) : HandleBase(vm, cell ? Value::cell(cell) : Value()) {}
  T* get() const { return value_.isCell() ? static_cast<T*>(value_.asCell()) : nullptr; }
  T* operator->() const { return get(); }
  void reset(T* cell) { value_ = cell ? Value::cell(cell) : Value(); }
};

}  // namespace twb::js
