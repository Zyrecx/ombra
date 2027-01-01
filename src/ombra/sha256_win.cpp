#include "ombra/sha256.h"

#include "ombra/util.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>

namespace ombra {

struct Sha256::Impl {
    BCRYPT_ALG_HANDLE  alg  = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool               ok   = false;
    ~Impl() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
};

Sha256::Sha256() : impl_(std::make_unique<Impl>()) {
    impl_->ok = BCryptOpenAlgorithmProvider(&impl_->alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
                BCryptCreateHash(impl_->alg, &impl_->hash, nullptr, 0, nullptr, 0, 0) >= 0;
}

Sha256::~Sha256() = default;

void Sha256::Update(const void* data, size_t size) {
    auto* at = static_cast<PUCHAR>(const_cast<void*>(data));
    while (impl_->ok && size > 0) {
        const ULONG part = static_cast<ULONG>(std::min<size_t>(size, 1u << 30));  // it counts in 32 bits
        impl_->ok = BCryptHashData(impl_->hash, at, part, 0) >= 0;
        at += part;
        size -= part;
    }
}

std::string Sha256::Finish() {
    unsigned char digest[32];
    if (!impl_->ok || BCryptFinishHash(impl_->hash, digest, sizeof(digest), 0) < 0) return {};
    return HexOf(digest, sizeof(digest));
}

}  // namespace ombra
