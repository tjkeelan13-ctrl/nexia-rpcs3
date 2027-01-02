#include "uwp_rpcn_recovery.h"

#include <array>
#include <cstring>
#include <windows.h>
#include <bcrypt.h>

// Existing Xbox resolver. BCryptGenRandom is already imported by the app.
// A console missing an optional CNG method can still start Nexia.
extern "C" void* uwp_lazy_lookup(const wchar_t* dll, const char* name);

namespace uwp_rpcn_recovery
{
	namespace
	{
		// v1 = magic | salt | nonce | ciphertext | authentication tag.
		// Authenticate the complete header. The version fixes the KDF cost
		// so no untrusted lengths or work factors are read from the file.
		constexpr std::string_view magic = "NXRPCN01";
		constexpr ULONG salt_size = 16, nonce_size = 12, tag_size = 16;
		constexpr ULONG header_size = magic.size() + salt_size + nonce_size;
		constexpr ULONG overhead = header_size + tag_size;
		static_assert(max_plaintext + overhead == max_encrypted);

		struct cng_api
		{
			decltype(&BCryptOpenAlgorithmProvider) start;
			decltype(&BCryptCloseAlgorithmProvider) close;
			decltype(&BCryptSetProperty) set;
			decltype(&BCryptDeriveKeyPBKDF2) derive;
			decltype(&BCryptGenerateSymmetricKey) generate;
			decltype(&BCryptDestroyKey) destroy;
			decltype(&BCryptEncrypt) encrypt;
			decltype(&BCryptDecrypt) decrypt;

			bool available() const
			{
				return start && close && set && derive && generate && destroy && encrypt && decrypt;
			}
		};

		const cng_api& cng()
		{
#define NEXIA_CNG_API(name) reinterpret_cast<decltype(&name)>(uwp_lazy_lookup(L"bcrypt.dll", #name))
			static const cng_api api{
				NEXIA_CNG_API(BCryptOpenAlgorithmProvider), NEXIA_CNG_API(BCryptCloseAlgorithmProvider),
				NEXIA_CNG_API(BCryptSetProperty), NEXIA_CNG_API(BCryptDeriveKeyPBKDF2),
				NEXIA_CNG_API(BCryptGenerateSymmetricKey), NEXIA_CNG_API(BCryptDestroyKey),
				NEXIA_CNG_API(BCryptEncrypt), NEXIA_CNG_API(BCryptDecrypt)
			};
#undef NEXIA_CNG_API
			return api;
		}

		struct operation
		{
			const cng_api& api;
			BCRYPT_ALG_HANDLE hmac{}, aes{};
			BCRYPT_KEY_HANDLE key{};
			std::array<UCHAR, 32> derived{};
			std::array<UCHAR, max_passphrase> password{};
			std::array<UCHAR, max_plaintext> clear{};

			explicit operation(const cng_api& functions) : api(functions) {}
			operation(const operation&) = delete;
			operation& operator=(const operation&) = delete;

			~operation()
			{
				SecureZeroMemory(clear.data(), clear.size());
				SecureZeroMemory(password.data(), password.size());
				SecureZeroMemory(derived.data(), derived.size());
				if (key) api.destroy(key);
				if (aes) api.close(aes, 0);
				if (hmac) api.close(hmac, 0);
			}

			bool prepare(std::string_view phrase, PUCHAR salt)
			{
				if (api.start(&hmac, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0 ||
					api.start(&aes, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0)
					return false;
				wchar_t mode[] = BCRYPT_CHAIN_MODE_GCM;
				if (api.set(aes, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(mode), sizeof(mode), 0) != 0)
					return false;

				std::memcpy(password.data(), phrase.data(), phrase.size());
				if (api.derive(hmac, password.data(), static_cast<ULONG>(phrase.size()), salt, salt_size,
					600'000, derived.data(), static_cast<ULONG>(derived.size()), 0) != 0)
					return false;
				// The provider owns the key object until BCryptDestroyKey.
				return api.generate(aes, &key, nullptr, 0, derived.data(), static_cast<ULONG>(derived.size()), 0) == 0;
			}
		};

		bool transform(bool writing, std::string_view input, std::string_view phrase, std::string& output)
		{
			if (phrase.size() < min_passphrase || phrase.size() > max_passphrase) return false;
			if (writing)
			{
				if (input.empty() || input.size() > max_plaintext) return false;
			}
			else if (input.size() <= overhead || input.size() > max_encrypted || !input.starts_with(magic))
				return false;

			const auto& api = cng();
			if (!api.available()) return false;
			operation op(api);
			std::array<UCHAR, max_encrypted> bytes{};
			const auto length = static_cast<ULONG>(writing ? input.size() : input.size() - overhead);
			auto* const salt = bytes.data() + magic.size();
			auto* const ciphertext = bytes.data() + header_size;
			if (writing)
			{
				std::memcpy(bytes.data(), magic.data(), magic.size());
				if (BCryptGenRandom(nullptr, salt, salt_size + nonce_size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
					return false;
				std::memcpy(op.clear.data(), input.data(), length);
			}
			else
				std::memcpy(bytes.data(), input.data(), input.size());

			if (!op.prepare(phrase, salt)) return false;
			BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth{};
			auth.cbSize = sizeof(auth);
			auth.dwInfoVersion = BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO_VERSION;
			auth.pbNonce = salt + salt_size;
			auth.cbNonce = nonce_size;
			auth.pbAuthData = bytes.data();
			auth.cbAuthData = header_size;
			auth.pbTag = ciphertext + length;
			auth.cbTag = tag_size;

			ULONG actual = 0;
			const auto status = writing
				? api.encrypt(op.key, op.clear.data(), length, &auth, nullptr, 0, ciphertext, length, &actual, 0)
				: api.decrypt(op.key, ciphertext, length, &auth, nullptr, 0, op.clear.data(), length, &actual, 0);
			// CNG can write tentative plaintext before authentication fails.
			// Only publish verified bytes. The operation wipes all other copies.
			if (status != 0 || actual != length) return false;
			if (writing)
				output.assign(reinterpret_cast<const char*>(bytes.data()), length + overhead);
			else
				output.assign(reinterpret_cast<const char*>(op.clear.data()), length);
			return true;
		}
	}

	bool seal(std::string_view plaintext, std::string_view passphrase, std::string& encrypted)
	{
		return transform(true, plaintext, passphrase, encrypted);
	}

	bool open(std::string_view encrypted, std::string_view passphrase, std::string& plaintext)
	{
		return transform(false, encrypted, passphrase, plaintext);
	}
}
