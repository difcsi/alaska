#pragma once

namespace alaska {
  // For fork (rt/init.cpp).
  void handle_callees_lock(void);
  void handle_callees_unlock(void);
}  // namespace alaska
