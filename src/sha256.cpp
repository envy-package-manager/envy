#include "sha256.h"

#include "file_read.h"
#include "platform.h"
#include "util.h"

#if defined(_WIN32)
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>  // aws-lc's, which TLS links already
#endif

#include <cstdint>
#include <cstring>
#include <string>
#include <system_error>

namespace envy {

namespace {

// Each of these asks the CPU it runs on for SHA instructions and has code for one without.
#if defined(_WIN32)

class hasher : unmovable {
 public:
  hasher() {
    check(BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0));
    check(BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0));
  }

  ~hasher() {
    if (hash_) { BCryptDestroyHash(hash_); }
    if (alg_) { BCryptCloseAlgorithmProvider(alg_, 0); }
  }

  void update(void const *data, std::size_t n) {
    check(BCryptHashData(hash_,
                         static_cast<PUCHAR>(const_cast<void *>(data)),
                         static_cast<ULONG>(n),
                         0));
  }

  void finish(sha256_t &out) {
    check(BCryptFinishHash(hash_, out.data(), static_cast<ULONG>(out.size()), 0));
  }

 private:
  static void check(NTSTATUS status) {
    if (!BCRYPT_SUCCESS(status)) {
      throw_runtime_error({ "sha256: BCrypt failed with status ", status });
    }
  }

  BCRYPT_ALG_HANDLE alg_{ nullptr };
  BCRYPT_HASH_HANDLE hash_{ nullptr };
};

#elif defined(__APPLE__)

class hasher : unmovable {
 public:
  hasher() { CC_SHA256_Init(&ctx_); }
  void update(void const *data, std::size_t n) {
    CC_SHA256_Update(&ctx_, data, static_cast<CC_LONG>(n));
  }
  void finish(sha256_t &out) { CC_SHA256_Final(out.data(), &ctx_); }

 private:
  CC_SHA256_CTX ctx_;
};

#else

class hasher : unmovable {
 public:
  hasher() { SHA256_Init(&ctx_); }
  void update(void const *data, std::size_t n) { SHA256_Update(&ctx_, data, n); }
  void finish(sha256_t &out) { SHA256_Final(out.data(), &ctx_); }

 private:
  SHA256_CTX ctx_;
};

#endif

}  // namespace

sha256_t sha256(std::filesystem::path const &file_path,
                byte_progress_cb_t const &progress) {
  if (!std::filesystem::exists(file_path)) {
    throw_runtime_error({ "sha256: file does not exist: ", file_path });
  }

  // A length is what makes this a bar rather than a spinner, so it is read before a byte
  // of content is, and handed straight to the shared reader -- one stat, not two.
  std::error_code size_ec;
  auto const total{ std::filesystem::file_size(file_path, size_ec) };
  if (size_ec) {
    throw_runtime_error({ "sha256: cannot size ", file_path, ": ", size_ec.message() });
  }

  // One file-reading path in the process: the same platform-native reader the subtree
  // hash uses, so read sizing, readahead and short-read handling are decided once.
  hasher h;
  std::uint64_t hashed{ 0 };
  file_read_chunks(file_native_path(file_path),
                   total,
                   [&](void const *data, std::size_t n) {
                     h.update(data, n);
                     hashed += n;
                     if (progress) { progress(hashed, total); }
                   });

  // An empty file reports nothing above, so its row still gets one terminal frame.
  if (progress) { progress(hashed, total); }

  sha256_t digest{};
  h.finish(digest);
  return digest;
}

void sha256_verify(std::string const &expected_hex, sha256_t const &actual_hash) {
  if (expected_hex.size() != 64) {
    throw_runtime_error({ "sha256_verify: expected hex string must be 64 characters, got ",
                          expected_hex.size() });
  }

  auto const expected_bytes{ util_hex_to_bytes(expected_hex) };
  if (expected_bytes.size() != 32) {
    throw_runtime_error(
        { "sha256_verify: hex conversion produced wrong size: ", expected_bytes.size() });
  }

  if (std::memcmp(expected_bytes.data(), actual_hash.data(), 32) != 0) {
    throw_runtime_error({ "SHA256 mismatch: expected ",
                          expected_hex,
                          " but got ",
                          util_bytes_to_hex(actual_hash.data(), actual_hash.size()) });
  }
}

}  // namespace envy
