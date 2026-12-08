void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println("ESP32 Serial Monitor Test");
  Serial.println("ESP32 is ready!");
}

void loop() {
  Serial.println("Hello from ESP32!");
  delay(1000);
}
