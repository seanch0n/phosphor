#pragma once

// The car page: a dash display for a 2018 Jetta. The two ends always show the blind-spot radar for each side; the
// middle shows what matters most right now (drowsiness, blind spot with the signal on, parking, reminders, a saved
// moment, start-up, else the cruising screen). Data comes from the car's Pi and the bumper ESP32s; until those exist,
// HTTP /cmd name=car sets it by hand and "demo" cycles through every screen.

#include <Arduino.h>
#include "../../../core/Board.h"

void Car_Draw(const DateTime &now);
void Car_Tap(int x, int y);  // in demo: next screen
uint32_t Car_FrameMs();
// Every loop. True while something the driver must see is up (alerts): the gadget then switches to the car page from
// any other page and goes back once it has cleared.
bool Car_Tick();
// HTTP /cmd name=car: demo | stop | start | bs=L0..2,R0..2 | park=LEFTCM,RIGHTCM | park=off | drowsy=1|0 |
// lights=1|0 | signal=SECONDS | moment | trip=MPG,NOWMPG,MILES,MINUTES | volts=V. Answers with the state as JSON.
String Car_Command(const String &arg);
