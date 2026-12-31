// SPDX-License-Identifier: MIT
// Fixed-size text formatter for journal lines, usable at any IRQL (zero allocation, integer only).
#pragma once
#include <stdint.h>

namespace epi {

template <uint32_t N>
class Line {
public:
    Line& operator<<(const char* s) {
        if (!s) return *this;
        while (*s) Put(*s++);
        return *this;
    }
    Line& Hex(uint64_t v) {
        *this << "0x";
        int shift = 60;
        while (shift && !(v >> shift)) shift -= 4;
        for (; shift >= 0; shift -= 4) Put("0123456789abcdef"[(v >> shift) & 15]);
        return *this;
    }
    Line& Dec(uint32_t v) {
        char digits[10];
        int n = 0;
        do digits[n++] = static_cast<char>('0' + v % 10);
        while (v /= 10);
        while (n) Put(digits[--n]);
        return *this;
    }
    const char* Text() const { return m_text; }
    uint32_t Length() const { return m_length; }

private:
    void Put(char c) {
        if (m_length < N - 1) m_text[m_length++] = c;
    }
    char m_text[N] = {};
    uint32_t m_length = 0;
};

}  // namespace epi
