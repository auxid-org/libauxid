// Auxid: The Rigid C++ Platform.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// The two plain headers for kernels and drivers. smoke.cpp uses them without an operating system.

#include <auxid/bytes.hpp>
#include <auxid/kernel.hpp>
#include <auxid/macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <span>
#include <type_traits>

import auxid;
import auxid.test;

using namespace au;

#define CHECK(...) check((__VA_ARGS__), #__VA_ARGS__)
#define CHECK_EQ(is, ...) check_eq((is), (__VA_ARGS__), #is)

namespace
{
  class SpinLock final : public kernel::ExclusiveLock
  {
public:
    constexpr SpinLock()
    {
    }

    // What a kernel would give back on release, such as the interrupt level.
    [[nodiscard]] auto acquire() const -> u8
    {
      while (m_taken.exchange(true, std::memory_order_acquire))
      {
      }
      return 7;
    }

    auto release(u8 before) const -> void
    {
      if (before != 7)
        panic("SpinLock::release: another state than acquire() gave");
      m_taken.store(false, std::memory_order_release);
    }

private:
    mutable std::atomic<bool> m_taken{false};
  };

  class CountingLock final : public kernel::ExclusiveLock
  {
public:
    constexpr CountingLock()
    {
    }

    auto acquire() const -> void
    {
      ++s_held;
    }

    auto release() const -> void
    {
      --s_held;
    }

    static inline int s_held = 0;
  };

  // Counts its readers, and stops at everything that would have to wait.
  class ReaderWriterLock final : public kernel::SharedLock
  {
public:
    constexpr ReaderWriterLock()
    {
    }

    auto acquire() const -> void
    {
      if (int free = 0; !m_users.compare_exchange_strong(free, WRITER))
        panic("ReaderWriterLock::acquire: somebody has it");
    }

    auto release() const -> void
    {
      if (m_users.exchange(0) != WRITER)
        panic("ReaderWriterLock::release: nobody writes");
    }

    // How many had it before.
    [[nodiscard]] auto acquire_shared() const -> int
    {
      const int before = m_users.fetch_add(1);
      if (before < 0)
        panic("ReaderWriterLock::acquire_shared: somebody writes");
      s_most_readers = std::max(s_most_readers, before + 1);
      return before;
    }

    auto release_shared(int before) const -> void
    {
      if (m_users.fetch_sub(1) < before)
        panic("ReaderWriterLock::release_shared: another state than acquire_shared() gave");
    }

    static inline int s_most_readers = 0;

private:
    static constexpr int WRITER = -1000;
    mutable std::atomic<int> m_users{0};
  };

  // Has no value of its own to begin with.
  struct Named
  {
    explicit constexpr Named(i32 of) : id(of)
    {
    }

    i32 id;
  };

  template<typename G>
  concept Changes = requires(G guard) { *guard = 1; };

  static_assert(kernel::SharedLockPolicy<ReaderWriterLock> && !kernel::SharedLockPolicy<SpinLock>);
  static_assert(Changes<kernel::LockGuard<i32, ReaderWriterLock>>);
  static_assert(!Changes<kernel::SharedGuard<i32, ReaderWriterLock>>);
  static_assert(!std::is_copy_constructible_v<kernel::SharedGuard<i32, ReaderWriterLock>>);

  constinit const kernel::SharedLocked<Named, ReaderWriterLock> g_named(Named(3));
  constinit const kernel::Locked<i32, SpinLock> g_count(1);
  constinit const Mutex<i32> g_hosted_count(1);
  constinit const Atomic<u32> g_atomic(3);

  // "User mode" is this buffer, from address 0x10000 on.
  struct FakeUserMemory
  {
    using Status = i32;
    static constexpr usize START = 0x10000;
    static inline std::array<u8, 64> s_bytes{};

    static auto copy_in(void *to, std::uintptr_t from, usize size, usize align) -> Status
    {
      if (from < START || !bytes::fits(s_bytes.size(), from - START, size) || from % align != 0)
        return -1;
      std::memcpy(to, s_bytes.data() + (from - START), size);
      return 0;
    }

    static auto copy_out(std::uintptr_t to, const void *from, usize size, usize align) -> Status
    {
      if (to < START || !bytes::fits(s_bytes.size(), to - START, size) || to % align != 0)
        return -1;
      std::memcpy(s_bytes.data() + (to - START), from, size);
      return 0;
    }
  };

  template<typename T> using User = kernel::UserPointer<T, FakeUserMemory>;

  struct Request
  {
    u32 size;
    u32 flags;
    User<u16> text;
  };

  AU_LAYOUT(Request, 8 + sizeof(void *), (size, 0), (flags, 4), (text, 8));

  struct WithBool
  {
    bool value;
  };

  struct WithPointer
  {
    const u8 *value;
  };

  struct Nested
  {
    Request requests[2];
    u32 low : 4;
    u32 high : 28;
  };

  static_assert(kernel::PlainData<Request> && kernel::PlainData<Nested> && kernel::PlainData<u8>);
  static_assert(!kernel::PlainData<WithBool> && !kernel::PlainData<WithPointer> && !kernel::PlainData<bool>);
  static_assert(!kernel::PlainData<std::byte> && !kernel::PlainData<f32> && !kernel::PlainData<const u8>);

  static_assert(!std::is_convertible_v<kernel::PhysicalAddress, kernel::VirtualAddress>);
  static_assert(!std::is_constructible_v<kernel::VirtualAddress, kernel::PhysicalAddress>);

  struct KernelTypesBlock final : test::Block
  {
    [[nodiscard]] auto get_name() const -> const char * override
    {
      return "kernel_types";
    }

    auto declare_tests() -> void override
    {
      add_test("load_and_store", [this] { return load_and_store(); });
      add_test("reader", [this] { return reader(); });
      add_test("writer", [this] { return writer(); });
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__) // Needs threads.
      add_test("locked_counts_right", [this] { return locked_counts_right(); });
#endif
      add_test("lock_is_released", [this] { return lock_is_released(); });
      add_test("many_can_read", [this] { return many_can_read(); });
      add_test("global_mutex", [this] { return global_mutex(); });
      add_test("device_registers", [this] { return device_registers(); });
      add_test("user_pointer", [this] { return user_pointer(); });
      add_test("addresses", [this] { return addresses(); });
    }

    auto load_and_store() -> bool
    {
      const std::array<u8, 9> data{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x88, 0xFF};
      const std::span<const u8, 9> fixed(data);
      if (!CHECK(bytes::load_le<u32, 0>(fixed) == 0x04030201u) ||
          !CHECK(bytes::load_be<u32, 4>(fixed) == 0x05060788u) ||
          !CHECK(bytes::load_le<u64, 0>(fixed) == 0x8807060504030201ull))
        return false;
      if (!CHECK(bytes::try_load_le<i8>(data, 8) == i8{-1}) || !CHECK(bytes::try_load_be<i16>(data, 7) == i16{-30465}))
        return false;
      if (!CHECK(!bytes::try_load_le<u16>(data, 8)) || !CHECK(!bytes::try_load_le<u16>(data, SIZE_MAX)) ||
          !CHECK(!bytes::try_load_be<u64>(data, 2)) || !CHECK(!bytes::try_take<4>(data, 6)))
        return false;

      std::array<u8, 4> out{};
      return CHECK(bytes::try_store_le<u16>(out, 0, 0x1234)) && CHECK(bytes::try_store_be<i16>(out, 2, -2)) &&
             CHECK(out == std::array<u8, 4>{0x34, 0x12, 0xFF, 0xFE}) && CHECK(!bytes::try_store_le<u16>(out, 3, 1)) &&
             CHECK(out[3] == 0xFE);
    }

    auto reader() -> bool
    {
      const std::array<u8, 8> packet{0x00, 0x03, 'a', 'b', 'c', 0x01, 0x00, 0x09};
      bytes::Reader from(packet);
      const auto length = from.read_be<u16>();
      if (!CHECK(length == u16{3}))
        return false;
      const auto body = from.take(*length);
      if (!CHECK(body && body->size() == 3 && (*body)[2] == 'c') || !CHECK(from.read_le<u16>() == u16{1}))
        return false;
      // What does not fit changes nothing.
      return CHECK(!from.read_le<u32>()) && CHECK(!from.take(2)) && CHECK(!from.skip(SIZE_MAX)) &&
             CHECK_EQ(from.remaining(), usize{1}) && CHECK(from.rest()[0] == 9) && CHECK(from.skip(1)) &&
             CHECK(from.is_at_end());
    }

    auto writer() -> bool
    {
      std::array<u8, 8> out{};
      out.fill(0xCC);
      bytes::Writer to(out);
      const std::array<u8, 2> body{7, 8};
      return CHECK(to.write_be<u16>(0x0102)) && CHECK(to.write_bytes(body)) && CHECK(to.write_zeros(2)) &&
             CHECK(!to.write_le<u32>(1)) && CHECK(!to.write_zeros(3)) && CHECK_EQ(to.written(), usize{6}) &&
             CHECK(to.write_le<u16>(0x0304)) && CHECK_EQ(to.remaining(), usize{0}) &&
             CHECK(out == std::array<u8, 8>{1, 2, 7, 8, 0, 0, 4, 3});
    }

    auto locked_counts_right() -> bool
    {
      *g_count.lock() = 0;
      {
        const auto add = [] {
          for (int i = 0; i < 20'000; ++i)
            *g_count.lock() += 1;
        };
        auto a = Thread::create(add);
        auto b = Thread::create(add);
        if (!CHECK(a.is_ok() && b.is_ok()))
          return false;
        a.unwrap().join();
        b.unwrap().join();
      }
      return CHECK_EQ(*g_count.lock(), 40'000);
    }

    auto lock_is_released() -> bool
    {
      const kernel::Locked<std::array<u8, 2>, CountingLock> pair;
      {
        auto held = pair.lock();
        (*held)[1] = 5;
        if (!CHECK_EQ(CountingLock::s_held, 1) || !CHECK_EQ(held->size(), usize{2}))
          return false;
      }
      if (!CHECK_EQ(CountingLock::s_held, 0) || !CHECK((*pair.lock())[1] == 5))
        return false;
      return CHECK_EQ(CountingLock::s_held, 0);
    }

    auto many_can_read() -> bool
    {
      const kernel::SharedLocked<std::array<u8, 2>, ReaderWriterLock> pair;
      {
        auto writer = pair.lock();
        (*writer)[1] = 5;
      }
      {
        const auto one = pair.share();
        const auto two = pair.share();
        if (!CHECK_EQ(ReaderWriterLock::s_most_readers, 2) || !CHECK((*one)[1] == 5 && two->size() == 2))
          return false;
      }
      // Stops the program if a reader is still there.
      (*pair.lock())[0] = 6;
      g_named.lock()->id += 1;
      return CHECK((*pair.share())[0] == 6) && CHECK_EQ(g_named.share()->id, 4);
    }

    auto global_mutex() -> bool
    {
      *g_hosted_count.lock() += 1;
      return CHECK(*g_hosted_count.lock() == 2) && CHECK_EQ(g_atomic.fetch_add(1), 3u) && CHECK_EQ(g_atomic.load(), 4u);
    }

    auto device_registers() -> bool
    {
      alignas(8) std::array<u32, 4> registers{0, 0x10, 0, 0};
      // SAFETY: the array stands for a device, and lives longer than what is made from it.
      AU_UNSAFE const kernel::DeviceMemory device(reinterpret_cast<std::uintptr_t>(registers.data()),
                                                  sizeof(registers));
      const auto control = device.find_register<u32>(4);
      if (!CHECK(control.has_value()))
        return false;
      control->set_bits(1);
      control->clear_bits(0x10);
      const u32 now = control->read();
      control->write(9);
      return CHECK_EQ(now, 1u) && CHECK_EQ(control->read(), 9u) && CHECK(!device.find_register<u32>(16)) &&
             CHECK(!device.find_register<u32>(2)) && CHECK(!device.find_register<u64>(12)) &&
             CHECK(device.find_register<u8>(15).has_value()) && CHECK(!device.find_register<u8>(SIZE_MAX));
    }

    auto user_pointer() -> bool
    {
      const User<Request> request(FakeUserMemory::START);
      if (!CHECK_EQ(request.copy_out(Request{3, 1, User<u16>(FakeUserMemory::START + 32)}), 0))
        return false;
      const std::array<u16, 3> text{'a', 'b', 'c'};
      if (!CHECK_EQ(User<u16>(FakeUserMemory::START + 32).copy_out(text), 0))
        return false;

      Request copy{};
      std::array<u16, 3> copied{};
      if (!CHECK_EQ(request.copy_in(copy), 0) || !CHECK_EQ(copy.size, 3u) || !CHECK_EQ(copy.text.copy_in(copied), 0))
        return false;
      return CHECK(copied == text) && CHECK(User<u16>().is_null()) && CHECK_EQ(User<u16>().copy_in(copied), -1) &&
             CHECK_EQ(User<u32>(FakeUserMemory::START + 62).copy_out(1), -1) &&
             CHECK_EQ(User<u32>(FakeUserMemory::START + 2).copy_out(1), -1) &&
             CHECK_EQ(User<u32>(UINTPTR_MAX).copy_out(1), -1);
    }

    auto addresses() -> bool
    {
      constexpr kernel::PhysicalAddress address(0x1234);
      static_assert(address.align_down(4096) == kernel::PhysicalAddress(0x1000));
      static_assert(address.try_align_up(4096) == kernel::PhysicalAddress(0x2000));
      static_assert(!kernel::PhysicalAddress(UINT64_MAX).try_align_up(4096));
      static_assert(!address.try_add(UINT64_MAX) && address.distance_from(kernel::PhysicalAddress(0x1000)) == 0x234u);
      static_assert(!kernel::PhysicalAddress(0).distance_from(address));
      return CHECK(address.offset_in(4096) == 0x234 && !address.is_aligned(8) && address.is_aligned(4));
    }
  };

  const test::AutoRegister<KernelTypesBlock> _registered;
} // namespace
