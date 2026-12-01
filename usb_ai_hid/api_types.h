// Types used in function signatures of usb_ai_hid.ino. They live in a header
// because the Arduino builder inserts auto-generated prototypes above any type
// defined in the .ino itself.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

// Why an action was rejected: the HTTP status and a message for the caller.
struct Failure {
  int status = 400;
  String err;
};

// Every action runs twice: run=false only validates, run=true performs it.
typedef bool (*Action)(JsonObjectConst, bool, Failure &);
