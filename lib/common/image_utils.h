#ifndef MISTRAL_IMAGE_UTILS_H
#define MISTRAL_IMAGE_UTILS_H

#include <cstddef>
#include <optional>
#include <string>

namespace mistral::utils
{
  // Client-side cap for a single image sent to the API. Mistral's docs
  // allow ~10 MB per image; the schema itself states no limit.
  inline constexpr std::size_t k_max_image_bytes = 10 * 1024 * 1024;

  // Base64-encode raw bytes.
  std::string base64_encode(const unsigned char* data, std::size_t len);
  std::string base64_encode(const std::string& data);

  // Decode a base64 string. Returns nullopt on invalid input.
  std::optional<std::string> base64_decode(const std::string& encoded);

  // MIME type for an image file extension (lowercase, without dot), or
  // nullopt when the extension is not a supported image type. Supported:
  // png, jpeg/jpg, webp, gif (non-animated) — the formats Mistral's
  // vision models accept.
  std::optional<std::string> mime_type_from_extension(const std::string& path);

  // True when the path has a supported image extension.
  bool is_image_path(const std::string& path);

  // Read a file in binary and return a data URL ("data:<mime>;base64,...").
  // Returns nullopt when the file cannot be read, the extension is not a
  // supported image type, or the file exceeds max_bytes.
  std::optional<std::string> load_image_data_url(const std::string& path, std::size_t max_bytes = k_max_image_bytes);

} // namespace mistral::utils

#endif // MISTRAL_IMAGE_UTILS_H
