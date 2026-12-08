// PrepBud wiring diagnostic (env:diag only, not part of the main firmware).
// Flash:  pio run -e diag -t upload      Back to normal:  pio run -e prepbud -t upload
//
// The OLED module has pull-up resistors on SDA and SCL. With the pin's internal
// pull-DOWN enabled, a pin that still reads HIGH is wired to the powered OLED.
// That shows where the SDA/SCL jumpers really land, then it tries I2C on those pins.
#include <Arduino.h>
#include <Wire.h>

// Every usable GPIO on the DevKitC-1 left header (top to bottom).
const int PINS[] = {4, 5, 6, 7, 15, 16, 17, 18, 8, 3, 46, 9, 10, 11, 12, 13, 14};
const int NPINS = sizeof(PINS) / sizeof(PINS[0]);

int scanBus(int sda, int scl) {
  Wire.end();
  Wire.begin(sda, scl, 100000);
  int found = 0;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      Serial.printf("    FOUND device 0x%02X with SDA=%d SCL=%d\n", a, sda, scl);
      found++;
    }
  }
  Wire.end();
  return found;
}

void setup() {
  Serial.begin(115200);
  delay(1500);
}

void loop() {
  Serial.println("\n=== PrepBud wiring diagnostic ===");
  int high[NPINS], nh = 0;
  Serial.print("Pins pulled HIGH by the OLED: ");
  for (int i = 0; i < NPINS; i++) {
    pinMode(PINS[i], INPUT_PULLDOWN);
  }
  delay(20);
  for (int i = 0; i < NPINS; i++) {
    if (digitalRead(PINS[i]) == HIGH) { high[nh++] = PINS[i]; Serial.printf("%d ", PINS[i]); }
  }
  Serial.println(nh ? "" : "NONE");

  // Contact test: with pull-UPs on, a pin you jumper to GND reads LOW.
  for (int i = 0; i < NPINS; i++) pinMode(PINS[i], INPUT_PULLUP);
  delay(20);
  Serial.print("Pins touching GND (contact test): ");
  int nl = 0;
  for (int i = 0; i < NPINS; i++)
    if (digitalRead(PINS[i]) == LOW) { Serial.printf("%d ", PINS[i]); nl++; }
  Serial.println(nl ? "" : "none");

  int found = scanBus(8, 9);
  for (int i = 0; i < nh; i++)
    for (int j = 0; j < nh; j++)
      if (i != j && !(high[i] == 8 && high[j] == 9)) found += scanBus(high[i], high[j]);

  if (found) Serial.println("RESULT: OLED answers (see SDA/SCL above).");
  else if (nh == 0) Serial.println("RESULT: no OLED pull-ups seen -> OLED unpowered (VCC/GND) or no SDA/SCL contact.");
  else Serial.println("RESULT: pull-ups seen but no I2C answer -> SDA/SCL swapped or a bad OLED.");
  delay(3000);
}
