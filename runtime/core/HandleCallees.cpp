/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * The functions alaska did not compile that take handles through a function pointer
 * (alaska_add_handle_callee, alaska.h). Compiled code asks at each such call out of its
 * module (alaska_takes_handles, translate.cpp), so lookups take no lock.
 */

#include <alaska.h>
#include <alaska/alaska.hpp>
#include <alaska/HandleCallees.hpp>
#include <pthread.h>

namespace {
  // Open addressing; at most half the slots are used, so every probe ends.
  struct Table {
    size_t size;  // a power of two
    size_t used;  // slots not EMPTY
    uintptr_t slots[];
  };
  constexpr uintptr_t EMPTY = 0, REMOVED = 1;

  Table *table = nullptr;
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // for changes

  inline size_t hash(uintptr_t fn) { return (fn >> 4) * 0x9E3779B97F4A7C15UL >> 20; }

  uintptr_t *find(Table *t, uintptr_t fn) {
    if (t == nullptr) return nullptr;
    for (size_t i = hash(fn);; i++) {
      uintptr_t *slot = &t->slots[i & (t->size - 1)];
      uintptr_t v = __atomic_load_n(slot, __ATOMIC_RELAXED);
      if (v == fn) return slot;
      if (v == EMPTY) return nullptr;
    }
  }

  void insert(Table *t, uintptr_t fn) {
    size_t i = hash(fn);
    while (t->slots[i & (t->size - 1)] > REMOVED) i++;
    uintptr_t *slot = &t->slots[i & (t->size - 1)];
    if (*slot == EMPTY) t->used++;
    __atomic_store_n(slot, fn, __ATOMIC_RELAXED);
  }

  // The old table stays allocated: a lookup may be in it.
  void rehash(void) {
    size_t size = 64;
    while (size < 4 * ((size_t)alaska_handle_callees + 1)) size *= 2;
    auto *t = (Table *)alaska_internal_calloc(1, sizeof(Table) + size * sizeof(uintptr_t));
    t->size = size;
    for (size_t i = 0; table != nullptr && i < table->size; i++) {
      if (table->slots[i] > REMOVED) insert(t, table->slots[i]);
    }
    __atomic_store_n(&table, t, __ATOMIC_RELEASE);
  }
}  // namespace

extern "C" {
int alaska_handle_callees = 0;

int alaska_is_handle_callee(void *fn) {
  return find(__atomic_load_n(&table, __ATOMIC_ACQUIRE), (uintptr_t)fn) != nullptr;
}

void alaska_add_handle_callee(void *fn) {
  if (fn == nullptr) return;
  pthread_mutex_lock(&lock);
  if (find(table, (uintptr_t)fn) == nullptr) {
    if (table == nullptr || 2 * (table->used + 1) > table->size) rehash();
    insert(table, (uintptr_t)fn);
    __atomic_fetch_add(&alaska_handle_callees, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&lock);
}

void alaska_remove_handle_callee(void *fn) {
  if (fn == nullptr) return;
  pthread_mutex_lock(&lock);
  if (uintptr_t *slot = find(table, (uintptr_t)fn)) {
    __atomic_store_n(slot, REMOVED, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&alaska_handle_callees, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&lock);
}
}

void alaska::handle_callees_lock(void) { pthread_mutex_lock(&lock); }
void alaska::handle_callees_unlock(void) { pthread_mutex_unlock(&lock); }
