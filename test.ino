const int RELAY_GREEN_PIN = 23;
const int RELAY_RED_PIN = 22;

const int BLINK_COUNT = 3;
const int BLINK_DELAY_MS = 300;

void setup() {
  Serial.begin(115200);

  pinMode(RELAY_GREEN_PIN, OUTPUT);
  pinMode(RELAY_RED_PIN, OUTPUT);

  turnBothOff();

  Serial.println("Relay test ready");
  Serial.println("Type 1 = blink red 3 times");
  Serial.println("Type 2 = blink green 3 times");
  Serial.println("Type 0 = turn both off");
  Serial.println("Type 3 = blink both 3 times");
  Serial.println("Type 4 = turn both on");
}

void loop() {
  if (!Serial.available()) {
    return;
  }

  char command = Serial.read();

  switch (command) {
    case '1':
      blinkRelay(RELAY_RED_PIN);
      break;

    case '2':
      blinkRelay(RELAY_GREEN_PIN);
      break;

    case '0':
      turnBothOff();
      Serial.println("Both relays OFF");
      break;

    case '3':
      blinkBothRelays();
      break;

    case '4':
      turnBothOn();
      Serial.println("Both relays ON");
      break;

    case '\n':
    case '\r':
      break;

    default:
      Serial.println("Unknown command. Use 0, 1, 2, 3, or 4.");
      break;
  }
}

void blinkRelay(int pin) {
  for (int i = 0; i < BLINK_COUNT; i++) {
    digitalWrite(pin, HIGH);
    delay(BLINK_DELAY_MS);
    digitalWrite(pin, LOW);
    delay(BLINK_DELAY_MS);
  }
}

void blinkBothRelays() {
  for (int i = 0; i < BLINK_COUNT; i++) {
    turnBothOn();
    delay(BLINK_DELAY_MS);
    turnBothOff();
    delay(BLINK_DELAY_MS);
  }
}

void turnBothOn() {
  digitalWrite(RELAY_GREEN_PIN, HIGH);
  digitalWrite(RELAY_RED_PIN, HIGH);
}

void turnBothOff() {
  digitalWrite(RELAY_GREEN_PIN, LOW);
  digitalWrite(RELAY_RED_PIN, LOW);
}
