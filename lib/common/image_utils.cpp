#include "common/image_utils.h"

#include <array>
#include <filesystem>
#include <fstream>

namespace mistral::utils
{
  namespace
  {
    constexpr char k_base64_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    int base64_value(char c)
    {
      if (c >= 'A' && c <= 'Z')
        return c - 'A';
      if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
      if (c >= '0' && c <= '9')
        return c - '0' + 52;
      if (c == '+')
        return 62;
      if (c == '/')
        return 63;
      return -1;
    }
  } // namespace

  std::string base64_encode(const unsigned char* data, std::size_t len)
  {
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (std::size_t i = 0; i < len; i += 3)
    {
      const unsigned int b0 = data[i];
      const unsigned int b1 = (i + 1 < len) ? data[i + 1] : 0;
      const unsigned int b2 = (i + 2 < len) ? data[i + 2] : 0;
      out += k_base64_alphabet[b0 >> 2];
      out += k_base64_alphabet[((b0 & 0x03) << 4) | (b1 >> 4)];
      out += (i + 1 < len) ? k_base64_alphabet[((b1 & 0x0F) << 2) | (b2 >> 6)] : '=';
      out += (i + 2 < len) ? k_base64_alphabet[b2 & 0x3F] : '=';
    }
    return out;
  }

  std::string base64_encode(const std::string& data)
  {
    return base64_encode(reinterpret_cast<const unsigned char*>(data.data()), data.size());
  }

  std::optional<std::string> base64_decode(const std::string& encoded)
  {
    std::string out;
    out.reserve((encoded.size() / 4) * 3);
    int val = 0;
    int bits = -8;
    for (char c : encoded)
    {
      if (c == '=')
        break; // padding: stop
      const int v = base64_value(c);
      if (v < 0)
        return std::nullopt;
      val = (val << 6) | v;
      bits += 6;
      if (bits >= 0)
      {
        out += static_cast<char>((val >> bits) & 0xFF);
        bits -= 8;
      }
    }
    return out;
  }

  std::optional<std::string> mime_type_from_extension(const std::string& path)
  {
    const auto ext = std::filesystem::path(path).extension().string();
    std::string lower;
    lower.reserve(ext.size());
    for (char c : ext)
      lower += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (lower == ".png")
      return "image/png";
    if (lower == ".jpeg" || lower == ".jpg")
      return "image/jpeg";
    if (lower == ".webp")
      return "image/webp";
    if (lower == ".gif")
      return "image/gif";
    return std::nullopt;
  }

  bool is_image_path(const std::string& path)
  {
    return mime_type_from_extension(path).has_value();
  }

  std::optional<std::string> load_image_data_url(const std::string& path, std::size_t max_bytes)
  {
    auto mime = mime_type_from_extension(path);
    if (!mime)
      return std::nullopt;

    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
      return std::nullopt;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > max_bytes)
      return std::nullopt;

    std::ifstream file(path, std::ios::binary);
    if (!file)
      return std::nullopt;
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
      return std::nullopt;

    return "data:" + *mime + ";base64," + base64_encode(bytes);
  }

} // namespace mistral::utils
