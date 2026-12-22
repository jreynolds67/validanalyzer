// Password for the generator settings (web.hpp), kept as a salted
// PBKDF2-HMAC-SHA256 hash so the file never holds the password itself.
#pragma once

#include "valid/json.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace valid::password {

std::array<std::uint8_t, 32> sha256(const std::string& data);
std::string pbkdf2_hex(const std::string& password, const std::string& salt, int iterations);

// `bytes` random bytes from the operating system, as lower-case hex.
std::string random_hex(int bytes);

// Compares every byte whatever the content, so timing tells nothing.
bool same(const std::string& a, const std::string& b);

// A new record for `password`: {"scheme", "iterations", "salt", "hash"}.
std::string make_record(const std::string& password);
// False for a wrong password and for a record that is not valid.
bool verify(const std::string& record, const std::string& password);
// The record held in a parsed document, as make_record() writes it; empty
// when it is not a valid one.
std::string record_from(const json::Value& v);

// The answer to a security question as it is hashed and compared: letters
// in lower case, no spaces at the ends, single spaces between words.
std::string normalize_answer(const std::string& answer);

}  // namespace valid::password
