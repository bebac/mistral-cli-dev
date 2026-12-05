#ifndef MISTRAL_TUI_TERMINAL_COLORS_H
#define MISTRAL_TUI_TERMINAL_COLORS_H

#include "cpptui.hpp"

#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <string>
#include <string_view>

namespace mistral::tui
{
  // -------------------------------------------------------------------------
  // Terminal default colours.
  //
  // The TUI paints every cell of its own grid, but the terminal still draws the
  // area around that grid - window padding, and any cell outside the painted
  // region - with the profile's default background. When the profile and the
  // theme disagree (a dark terminal running the light theme, say) that area
  // shows up as a border in the wrong colour.
  //
  // OSC 11 / OSC 10 set the default background / foreground for the session, so
  // the area the terminal draws itself matches the theme. Undoing that is the
  // hard part: OSC 111 / OSC 110 (reset to the profile's colours) are
  // implemented by far fewer terminals than OSC 10/11 themselves, so a terminal
  // that honours the tint often ignores the reset and stays tinted after exit.
  //
  // Instead the terminal is asked for its current defaults up front (OSC 11;?
  // and OSC 10;?) and the reported colours are put back on exit. That only
  // relies on the set sequences, which are the ones the terminal has already
  // proven it implements by answering the query.
  // -------------------------------------------------------------------------

  /// @brief OSC 11: set the terminal's default background colour.
  /// @param c The colour to use. A default (unset) colour yields an empty
  ///          string, since there is nothing meaningful to send.
  /// @return The escape sequence, or an empty string for a default colour.
  inline std::string osc_set_default_background(const cpptui::Color& c)
  {
    if (c.is_default)
      return {};

    return std::format(
      "\033]11;rgb:{:02x}/{:02x}/{:02x}\033\\",
      static_cast<unsigned>(c.r),
      static_cast<unsigned>(c.g),
      static_cast<unsigned>(c.b)
    );
  }

  /// @brief OSC 10: set the terminal's default foreground colour.
  /// @param c The colour to use. A default (unset) colour yields an empty
  ///          string, since there is nothing meaningful to send.
  /// @return The escape sequence, or an empty string for a default colour.
  inline std::string osc_set_default_foreground(const cpptui::Color& c)
  {
    if (c.is_default)
      return {};

    return std::format(
      "\033]10;rgb:{:02x}/{:02x}/{:02x}\033\\",
      static_cast<unsigned>(c.r),
      static_cast<unsigned>(c.g),
      static_cast<unsigned>(c.b)
    );
  }

  /// @brief OSC 11;? + OSC 10;?: ask the terminal for its default colours.
  /// @return The escape sequence that queries both defaults.
  inline std::string osc_query_default_colors()
  {
    return "\033]11;?\033\\\033]10;?\033\\";
  }

  /// @brief The terminal's own default colours, as reported by the terminal.
  /// A default (unset) colour means the terminal did not report that half.
  struct default_colors
  {
    cpptui::Color background;
    cpptui::Color foreground;
  };

  namespace detail
  {
    /// @brief Hex digit value, or -1 when @p c is not a hex digit.
    inline int hex_value(char c)
    {
      if (c >= '0' && c <= '9')
        return c - '0';
      if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
      if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
      return -1;
    }

    /// @brief Scale an X11 rgb component (1-4 hex digits) to 8 bits.
    inline std::uint8_t scale_component(std::string_view digits)
    {
      unsigned value = 0;
      for (char c : digits)
        value = value * 16 + static_cast<unsigned>(hex_value(c));

      switch (digits.size())
      {
        case 1:
          return static_cast<std::uint8_t>(value * 17);
        case 2:
          return static_cast<std::uint8_t>(value);
        case 3:
          return static_cast<std::uint8_t>(value >> 4);
        default:
          return static_cast<std::uint8_t>(value >> 8);
      }
    }

    /// @brief Parse one "rgb:r/g/b" reply for @p osc (10 or 11) into @p out.
    /// @return true when a complete reply was found.
    inline bool parse_reply(std::string_view reply, std::string_view osc, cpptui::Color& out)
    {
      const std::string prefix = std::format("\033]{};rgb:", osc);
      const auto start = reply.find(prefix);
      if (start == std::string_view::npos)
        return false;

      std::size_t pos = start + prefix.size();
      std::uint8_t rgb[3]{};
      for (int i = 0; i < 3; ++i)
      {
        const auto digits_start = pos;
        while (pos < reply.size() && hex_value(reply[pos]) >= 0)
          ++pos;

        const auto digits = pos - digits_start;
        if (digits == 0 || digits > 4)
          return false;

        rgb[i] = scale_component(reply.substr(digits_start, digits));

        if (i < 2)
        {
          if (pos >= reply.size() || reply[pos] != '/')
            return false;
          ++pos;
        }
      }

      out = cpptui::Color(rgb[0], rgb[1], rgb[2]);
      return true;
    }
  } // namespace detail

  /// @brief Extract the OSC 11 / OSC 10 replies from @p reply into @p colors.
  /// Halves the terminal did not answer are left default.
  inline void parse_default_color_replies(std::string_view reply, default_colors& colors)
  {
    detail::parse_reply(reply, "11", colors.background);
    detail::parse_reply(reply, "10", colors.foreground);
  }

  /// @brief Ask the terminal for its default background and foreground.
  ///
  /// Sends OSC 11;? and OSC 10;? and reads the replies for up to @p timeout_ms.
  /// Terminals that do not implement the query do not answer, and the returned
  /// colours stay default. The terminal is briefly taken out of canonical mode
  /// so the (newline-less) replies can be read; any late reply is discarded so
  /// it cannot reach the TUI as stray input.
  inline default_colors query_default_colors(int timeout_ms = 150)
  {
    default_colors colors;

    struct termios original{};
    if (::tcgetattr(STDIN_FILENO, &original) != 0)
      return colors;

    struct termios raw = original;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0)
      return colors;

    std::cout << osc_query_default_colors();
    std::cout.flush();

    std::string reply;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
      const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();

      struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
      if (::poll(&pfd, 1, static_cast<int>(remaining)) <= 0)
        break;

      char buf[128];
      const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
      if (n <= 0)
        break;

      reply.append(buf, static_cast<std::size_t>(n));
      parse_default_color_replies(reply, colors);

      if (!colors.background.is_default && !colors.foreground.is_default)
        break;
    }

    ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
    return colors;
  }

} // namespace mistral::tui

#endif // MISTRAL_TUI_TERMINAL_COLORS_H