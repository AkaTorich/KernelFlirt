/**
 * @file src/fileformat/utils/crypto.cpp
 * @brief Crypto functions.
 * @copyright (c) 2020 Avast Software, licensed under the MIT license
 */

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <vector>

#ifdef RETDEC_HAVE_OPENSSL
#include <openssl/md5.h>
#include <openssl/sha.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#error "RetDec needs OpenSSL on this platform"
#endif

#include "retdec/fileformat/utils/crypto.h"
#include "retdec/utils/conversion.h"
#include "retdec/utils/crc32.h"

#ifndef RETDEC_HAVE_OPENSSL
namespace {

constexpr std::size_t MD5_DIGEST_LENGTH = 16;
constexpr std::size_t SHA_DIGEST_LENGTH = 20;
constexpr std::size_t SHA256_DIGEST_LENGTH = 32;

/**
 * Hash @a data with a Windows CNG algorithm (BCRYPT_MD5_ALGORITHM, ...).
 * The digest is left zeroed if CNG fails.
 */
void cngHash(LPCWSTR algorithm, const unsigned char *data, std::uint64_t length, unsigned char *digest, std::size_t digestLength)
{
	BCRYPT_ALG_HANDLE alg = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	if (BCryptOpenAlgorithmProvider(&alg, algorithm, nullptr, 0) < 0)
		return;
	if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0)
	{
		// BCryptHashData takes a 32-bit length, feed big inputs in chunks.
		const std::uint64_t chunk = 0x40000000;
		bool ok = true;
		for (std::uint64_t done = 0; ok && done < length; done += chunk)
		{
			ULONG part = static_cast<ULONG>(std::min(chunk, length - done));
			ok = BCryptHashData(hash, const_cast<PUCHAR>(data + done), part, 0) >= 0;
		}
		if (ok)
			BCryptFinishHash(hash, digest, static_cast<ULONG>(digestLength), 0);
		BCryptDestroyHash(hash);
	}
	BCryptCloseAlgorithmProvider(alg, 0);
}

void MD5(const unsigned char *data, std::uint64_t length, unsigned char *digest)
{
	cngHash(BCRYPT_MD5_ALGORITHM, data, length, digest, MD5_DIGEST_LENGTH);
}

void SHA1(const unsigned char *data, std::uint64_t length, unsigned char *digest)
{
	cngHash(BCRYPT_SHA1_ALGORITHM, data, length, digest, SHA_DIGEST_LENGTH);
}

void SHA256(const unsigned char *data, std::uint64_t length, unsigned char *digest)
{
	cngHash(BCRYPT_SHA256_ALGORITHM, data, length, digest, SHA256_DIGEST_LENGTH);
}

} // anonymous namespace
#endif // !RETDEC_HAVE_OPENSSL

namespace retdec {
namespace fileformat {

/**
 * @brief Count CRC32 of @a data.
 * @param[in] data Input data.
 * @param[in] length Length of input data.
 * @return CRC32 of input data.
 */
std::string getCrc32(const unsigned char *data, std::uint64_t length)
{
	retdec::utils::CRC32 crc;
	return crc(data, length);
}

/**
 * @brief Count MD5 of @a data.
 * @param[in] data Input data.
 * @param[in] length Length of input data.
 * @return MD5 of input data.
 */
std::string getMd5(const unsigned char *data, std::uint64_t length)
{
	std::vector<unsigned char> digest(MD5_DIGEST_LENGTH);
	MD5(data, length, digest.data());

	std::string md5;
	retdec::utils::bytesToHexString(digest, md5, 0, 0, false);
	return md5;
}

/**
 * @brief Count SHA1 of @a data.
 * @param[in] data Input data.
 * @param[in] length Length of input data.
 * @return SHA256 of input data.
 */
std::string getSha1(const unsigned char *data, std::uint64_t length)
{
	std::vector<unsigned char> digest(SHA_DIGEST_LENGTH);
	SHA1(data, length, digest.data());

	std::string sha;
	retdec::utils::bytesToHexString(digest, sha, 0, 0, false);
	return sha;
}

/**
 * @brief Count SHA256 of @a data.
 * @param[in] data Input data.
 * @param[in] length Length of input data.
 * @return SHA256 of input data.
 */
std::string getSha256(const unsigned char *data, std::uint64_t length)
{
	std::vector<unsigned char> digest(SHA256_DIGEST_LENGTH);
	SHA256(data, length, digest.data());

	std::string sha;
	retdec::utils::bytesToHexString(digest, sha, 0, 0, false);
	return sha;
}

} // namespace fileformat
} // namespace retdec
