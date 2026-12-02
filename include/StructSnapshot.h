#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

#include "utils.h"

template <typename Structure>
class StructSnapshot {
public:
  explicit StructSnapshot(const Structure& source) : source(source), snapshot(source) {}

  // Compare the live field with the corresponding field in the private snapshot.
  template <typename Field>
  bool equals(const Field* field, float tolerance = 0.0001f) const {
    const auto index = offset(field);
    if (index >= sizeof(Structure) || sizeof(Field) > sizeof(Structure) - index) {
      return false;
    }

    const auto* previous = reinterpret_cast<const Field*>(
      reinterpret_cast<const unsigned char*>(&snapshot) + index
    );

    if constexpr (std::is_array_v<Field>) {
      return text(*field) == text(*previous);

    } else if constexpr (std::is_same_v<Field, float>) {
      return !isFloatDifferent(*field, *previous, tolerance);

    } else {
      return *field == *previous;
    }
  }

  template <typename Field>
  void set(const Field* field, const Field* value = nullptr) {
    static_assert(std::is_trivially_copyable_v<Field>, "Field must be trivially copyable");
    const auto index = offset(field);
    if (index >= sizeof(Structure) || sizeof(Field) > sizeof(Structure) - index) {
      return;
    }

    std::memcpy(reinterpret_cast<unsigned char*>(&snapshot) + index, value != nullptr ? value : field, sizeof(Field));
  }

private:
  const Structure& source;
  Structure snapshot;

  // A fixed-size settings buffer may have no terminator or have unused trailing bytes.
  template <std::size_t N>
  static std::string_view text(const char (&value)[N]) {
    const std::string_view buffer(value, N);
    return buffer.substr(0, buffer.find('\0'));
  }

  std::size_t offset(const void* field) const {
    const auto base = reinterpret_cast<std::uintptr_t>(&source);
    const auto address = reinterpret_cast<std::uintptr_t>(field);
    if (field == nullptr || address < base) {
      return sizeof(Structure);
    }

    return address - base;
  }
};
