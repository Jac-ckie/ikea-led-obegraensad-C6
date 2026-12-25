#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// The lamp knows only these colors. A hub can send millions of shades and there is no
// way to tell it that a light has fewer, so every shade counts as one of them.
struct FixedColor
{
  const char *name;
  uint8_t rgb[3]; // only for the Web GUI
};

constexpr uint8_t WHITE = 0;
constexpr FixedColor FIXED_COLORS[] = {{"White", {255, 255, 255}},
                                       {"Red", {255, 30, 30}},
                                       {"Yellow", {255, 220, 0}},
                                       {"Green", {0, 200, 60}},
                                       {"Blue", {30, 80, 255}},
                                       {"Pink", {255, 40, 200}}};
constexpr uint8_t FIXED_COLOR_COUNT = sizeof(FIXED_COLORS) / sizeof(FIXED_COLORS[0]);

// CIE x and y as a hub sends them, 65536 is 1.0. The function of the Zigbee library makes
// all colors too pale, which would turn some of them into white.
inline void xyToRgb(uint16_t rawX, uint16_t rawY, uint8_t (&rgb)[3])
{
  const float x = rawX / 65536.0f;
  const float y = std::max(rawY / 65536.0f, 0.001f);
  const float X = x / y;
  const float Z = (1.0f - x - y) / y;
  const float linear[3] = {3.2406f * X - 1.5372f - 0.4986f * Z,
                           -0.9689f * X + 1.8758f + 0.0415f * Z,
                           0.0557f * X - 0.2040f + 1.0570f * Z};
  const float high = std::max({linear[0], linear[1], linear[2], 0.001f});
  for (int i = 0; i < 3; i++)
  {
    // a gamma of 2 is close enough to sRGB
    rgb[i] = std::sqrt(std::max(linear[i], 0.0f) / high) * 255.0f;
  }
}

// 0 (gray) to 100
inline int saturationOf(const uint8_t (&rgb)[3])
{
  const int high = std::max({rgb[0], rgb[1], rgb[2]});
  const int low = std::min({rgb[0], rgb[1], rgb[2]});
  return high == 0 ? 0 : (high - low) * 100 / high;
}

// index of the fixed color that a shade counts as
inline uint8_t toFixedColor(const uint8_t (&rgb)[3])
{
  const int r = rgb[0];
  const int g = rgb[1];
  const int b = rgb[2];
  const int high = std::max({r, g, b});
  const int range = high - std::min({r, g, b});
  const int saturation = saturationOf(rgb);
  if (saturation < 30)
  {
    return WHITE;
  }
  int hue;
  if (high == r)
  {
    hue = (g - b) * 60 / range;
  }
  else if (high == g)
  {
    hue = (b - r) * 60 / range + 120;
  }
  else
  {
    hue = (r - g) * 60 / range + 240;
  }
  hue = (hue + 360) % 360;

  // candle light and warm white are far from gray, but still whites
  if (hue >= 22 && hue <= 50 && saturation < 85)
  {
    return WHITE;
  }
  constexpr struct
  {
    int until;
    uint8_t color;
  } HUES[] = {{35, 1}, {70, 2}, {180, 3}, {260, 4}, {345, 5}};
  for (const auto &entry : HUES)
  {
    if (hue < entry.until)
    {
      return entry.color;
    }
  }
  return 1; // red is on both ends
}
