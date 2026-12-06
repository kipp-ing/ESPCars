---
name: espcars-led-rule
description: Review the LED rule when YAML or C++ changes LED colors, brightness, status patterns or board identity.
---

# LED review

[HIL.md §LEDs](../../../tests/hil/HIL.md#leds) states:

> Hue is identity: Cyan cyan, Yellow yellow. Brightness is state: steady 20% idle,
> 20↔35% activity, a 35% fault blip. Always below 40%; red is reserved for errors.

Purple has no LED and reports through its console. Cyan stays cyan; Yellow
stays yellow. A brightness ≥ 0.40 in YAML or C++, or red for a non-error, is a
blocker. Check computed brightness and automation paths as well as literals.
