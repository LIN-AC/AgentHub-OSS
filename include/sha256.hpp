#ifndef SHA256_HPP
#define SHA256_HPP

#include <array>
#include <string_view>

using Sha256Digest = std::array<unsigned char, 32>;

/** @brief Compute SHA-256 over the supplied bytes without interpreting them as text. */
Sha256Digest sha256(std::string_view bytes);

#endif
