#include "sha256.hpp"

#include <limits>
#include <memory>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/evp.h>
#endif

#include "agent_hub_error.hpp"

Sha256Digest sha256(std::string_view bytes)
{
    Sha256Digest digest{};
#ifdef _WIN32
    BCRYPT_ALG_HANDLE provider = nullptr;
    if (BCryptOpenAlgorithmProvider(&provider, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        throw AgentHubError("Cannot open SHA-256 provider");
    const auto close_provider = [](BCRYPT_ALG_HANDLE handle) { BCryptCloseAlgorithmProvider(handle, 0); };
    const std::unique_ptr<void, decltype(close_provider)> algorithm(provider, close_provider);

    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(provider, &hash, nullptr, 0, nullptr, 0, 0) != 0)
        throw AgentHubError("Cannot create SHA-256 digest");
    const std::unique_ptr<void, decltype(&BCryptDestroyHash)> hashing(hash, BCryptDestroyHash);

    auto *input = reinterpret_cast<PUCHAR>(const_cast<char *>(bytes.data()));
    if (bytes.size() > std::numeric_limits<ULONG>::max() ||
        BCryptHashData(hash, input, static_cast<ULONG>(bytes.size()), 0) != 0 ||
        BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) != 0)
        throw AgentHubError("Cannot compute SHA-256 digest");
#else
    unsigned int size = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1 ||
        size != digest.size())
        throw AgentHubError("Cannot compute SHA-256 digest");
#endif
    return digest;
}
