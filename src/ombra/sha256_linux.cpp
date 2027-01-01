#include "ombra/sha256.h"

#include <glib.h>

namespace ombra {

struct Sha256::Impl {
    GChecksum* const hash = g_checksum_new(G_CHECKSUM_SHA256);
    ~Impl() { g_checksum_free(hash); }
};

Sha256::Sha256() : impl_(std::make_unique<Impl>()) {}

Sha256::~Sha256() = default;

void Sha256::Update(const void* data, size_t size) {
    // Nothing to add, and GLib refuses a null pointer.
    if (size > 0) g_checksum_update(impl_->hash, static_cast<const guchar*>(data), static_cast<gssize>(size));
}

std::string Sha256::Finish() { return g_checksum_get_string(impl_->hash); }

}  // namespace ombra
