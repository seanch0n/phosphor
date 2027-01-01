#pragma once
#include <Arduino.h>

// New Year's ball drop, timed to Times Square: midnight Eastern, whatever time zone the board is set to.
void Ball_Draw();
void Ball_Tap(int x, int y);
uint32_t Ball_FrameMs();
bool Ball_Wants();  // true from 70 s before midnight ET to 2 min after: the page asks for the screen
String Ball_Command(const String &arg);
