#include "doctest/doctest.h"
#include "tui/tui_terminal_colors.h"

#include <string>

TEST_CASE("osc_set_default_background emits an xterm rgb: colour")
{
  const cpptui::Color c(0xef, 0xf1, 0xf5); // Catppuccin Latte base
  CHECK(mistral::tui::osc_set_default_background(c) == "\033]11;rgb:ef/f1/f5\033\\");
}

TEST_CASE("osc_set_default_foreground emits an xterm rgb: colour")
{
  const cpptui::Color c(0x4c, 0x4f, 0x69); // Catppuccin Latte text
  CHECK(mistral::tui::osc_set_default_foreground(c) == "\033]10;rgb:4c/4f/69\033\\");
}

TEST_CASE("default colours produce no escape sequence")
{
  const cpptui::Color unset;
  REQUIRE(unset.is_default);
  CHECK(mistral::tui::osc_set_default_background(unset).empty());
  CHECK(mistral::tui::osc_set_default_foreground(unset).empty());
}

TEST_CASE("osc_query_default_colors asks for background and foreground")
{
  CHECK(mistral::tui::osc_query_default_colors() == "\033]11;?\033\\\033]10;?\033\\");
}

TEST_CASE("parse_default_color_replies reads 4-digit xterm replies")
{
  mistral::tui::default_colors colors;
  mistral::tui::parse_default_color_replies(
    "\033]11;rgb:1e1e/1e1e/2e2e\033\\\033]10;rgb:cdcd/d6d6/f4f4\033\\", colors
  );

  REQUIRE_FALSE(colors.background.is_default);
  CHECK(colors.background == cpptui::Color(0x1e, 0x1e, 0x2e));
  REQUIRE_FALSE(colors.foreground.is_default);
  CHECK(colors.foreground == cpptui::Color(0xcd, 0xd6, 0xf4));
}

TEST_CASE("parse_default_color_replies accepts BEL-terminated 2-digit replies")
{
  mistral::tui::default_colors colors;
  mistral::tui::parse_default_color_replies("\033]11;rgb:ef/f1/f5\a", colors);

  REQUIRE_FALSE(colors.background.is_default);
  CHECK(colors.background == cpptui::Color(0xef, 0xf1, 0xf5));
  CHECK(colors.foreground.is_default);
}

TEST_CASE("parse_default_color_replies ignores other replies and partial replies")
{
  mistral::tui::default_colors colors;
  mistral::tui::parse_default_color_replies("\033]4;1;rgb:0000/0000/0000\033\\", colors);
  CHECK(colors.background.is_default);
  CHECK(colors.foreground.is_default);

  mistral::tui::parse_default_color_replies("\033]11;rgb:1e1e/1e", colors);
  CHECK(colors.background.is_default);
}
