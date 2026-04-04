// Version mise à jour complète du fichier "#include _Wire.h_.txt"
// Mapping EXACT selon ta dernière spécification:
//  - 74HC595 [1] : Feu1 bits 0,1,2 ; Feu2 bits 3,4,5
//  - 74HC595 [2] : Feu3 bits 8,9,10 ; Feu4 bits 11,12,13
//  - 74HC595 [3] : Piétons bits 16..23 (Q0..Q7 -> 16..23)
// ESP32 pins: DATA=25, CLOCK=26, LATCH=27
// Tâches FreeRTOS : feux (core1), parking (core0), LCD (core0)

#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>

// ─── Broches ─────────────────────────────────────────────────
#define DATA_PIN     25
#define CLOCK_PIN    26
#define LATCH_PIN    27
#define BUZZER       23
#define TRIG_ENTREE  18
#define ECHO_ENTREE  19
#define TRIG_SORTIE  16
#define ECHO_SORTIE  17
#define RELAIS       13
#define SERVO_PIN     2

// ─── Durées (secondes) ────────────────────────────────────────
#define TEMPS_VERT    5
#define TEMPS_JAUNE   2
#define TEMPS_PIETON  6
#define TEMPS_PAUSE   1   // sera plafonné à 1s dans le code

// ──────────────────────────────────────────────────────────────
//  MAPPING (indices de bit 0..23) selon ta demande
// ──────────────────────────────────────────────────────────────
// 74HC595 [1]
#define FEU1_R  0   // Q0
#define FEU1_J  1   // Q1
#define FEU1_V  2   // Q2
#define FEU2_R  3   // Q3
#define FEU2_J  4   // Q4
#define FEU2_V  5   // Q5

// 74HC595 [2]  (bits 8..15)
#define FEU3_R  8   // Q3-Q5 -> bits 8,9,10 (selon ta spécification)
#define FEU3_J  9
#define FEU3_V  10
#define FEU4_R  11  // Q0-Q2 -> bits 11,12,13 (selon ta spécification)
#define FEU4_J  12
#define FEU4_V  13

// 74HC595 [3] (bits 16..23) - piétons
#define PIETON_A_R 16
#define PIETON_A_V 17
#define PIETON_B_R 18
#define PIETON_B_V 19
#define PIETON_C_R 20
#define PIETON_C_V 21
#define PIETON_D_R 22
#define PIETON_D_V 23

// ──────────────────────────────────────────────────────────────
//  États initiaux : tous véhicules rouges, piétons rouges
//  On utilise une variable 32-bit pour représenter les 24 bits
static volatile uint32_t leds = 0;

// Variables parking
static volatile int placesLibres = 4;
static const    int PLACES_MAX   = 4;

LiquidCrystal_I2C lcd(0x27, 16, 2);
Servo servoBarriere;
static SemaphoreHandle_t ledsMutex;

// ──────────────────────────────────────────────────────────────
//  BAS NIVEAU : écriture atomique sur les 3 registres
//  On envoie octet (bits16..23) puis (bits8..15) puis (bits0..7)
// ──────────────────────────────────────────────────────────────
void updateShiftRegisterFromLeds(uint32_t state) {
  // state contient les 24 bits (0..23)
  uint8_t byte1 = (uint8_t)(state & 0xFF);         // registre 1 (bits 0..7)
  uint8_t byte2 = (uint8_t)((state >> 8) & 0xFF);  // registre 2 (bits 8..15)
  uint8_t byte3 = (uint8_t)((state >> 16) & 0xFF); // registre 3 (bits 16..23)

  digitalWrite(LATCH_PIN, LOW);
  // On pousse d'abord le registre 3 (piétons), puis 2, puis 1
  shiftOut(DATA_PIN, CLOCK_PIN, MSBFIRST, byte3);
  shiftOut(DATA_PIN, CLOCK_PIN, MSBFIRST, byte2);
  shiftOut(DATA_PIN, CLOCK_PIN, MSBFIRST, byte1);
  digitalWrite(LATCH_PIN, HIGH);
}

// Écrire l'état complet (thread-safe)
void writeLedsAtomic(uint32_t newState) {
  if (xSemaphoreTake(ledsMutex, portMAX_DELAY) == pdTRUE) {
    leds = newState;
    updateShiftRegisterFromLeds(leds);
    xSemaphoreGive(ledsMutex);
  }
}

// Lire l'état (thread-safe)
uint32_t readLedsAtomic() {
  uint32_t s;
  if (xSemaphoreTake(ledsMutex, portMAX_DELAY) == pdTRUE) {
    s = leds;
    xSemaphoreGive(ledsMutex);
  } else {
    s = leds;
  }
  return s;
}

// Modifie un bit localement et applique (thread-safe)
void setBitAndApply(int bitIndex, bool value) {
  uint32_t s = readLedsAtomic();
  if (value) s |= (1UL << bitIndex);
  else      s &= ~(1UL << bitIndex);
  writeLedsAtomic(s);
}

// ──────────────────────────────────────────────────────────────
//  PRIMITIVES HAUT NIVEAU (atomiques) pour sécurité
// ──────────────────────────────────────────────────────────────

// Forcer toutes les voies véhicules au rouge (ne touche pas aux piétons)
void setAllVehiclesRed() {
  uint32_t s = readLedsAtomic();
  // Feu1
  s &= ~((1UL<<FEU1_V) | (1UL<<FEU1_J)); // verts/jaunes off
  s |=  (1UL<<FEU1_R);                   // rouge on
  // Feu2
  s &= ~((1UL<<FEU2_V) | (1UL<<FEU2_J));
  s |=  (1UL<<FEU2_R);
  // Feu3
  s &= ~((1UL<<FEU3_V) | (1UL<<FEU3_J));
  s |=  (1UL<<FEU3_R);
  // Feu4
  s &= ~((1UL<<FEU4_V) | (1UL<<FEU4_J));
  s |=  (1UL<<FEU4_R);

  writeLedsAtomic(s);
}

// Forcer tous les piétons au rouge (ne touche pas aux véhicules)
void setAllPedestriansRed() {
  uint32_t s = readLedsAtomic();
  // piétons verts off, rouges on
  s &= ~((1UL<<PIETON_A_V)|(1UL<<PIETON_B_V)|(1UL<<PIETON_C_V)|(1UL<<PIETON_D_V));
  s |=  ((1UL<<PIETON_A_R)|(1UL<<PIETON_B_R)|(1UL<<PIETON_C_R)|(1UL<<PIETON_D_R));
  writeLedsAtomic(s);
}

// Démarrer phase piéton (tous les piétons verts) — n'appeler que si véhicules sont rouges
void startPedestrianPhase(int dureeSec) {
  // S'assurer que toutes les voies véhicules sont rouges
  setAllVehiclesRed();
  vTaskDelay(pdMS_TO_TICKS(200)); // court délai pour stabiliser

  uint32_t s = readLedsAtomic();
  // piétons : rouges OFF, verts ON
  s &= ~((1UL<<PIETON_A_R)|(1UL<<PIETON_B_R)|(1UL<<PIETON_C_R)|(1UL<<PIETON_D_R));
  s |=  ((1UL<<PIETON_A_V)|(1UL<<PIETON_B_V)|(1UL<<PIETON_C_V)|(1UL<<PIETON_D_V));
  writeLedsAtomic(s);

  digitalWrite(BUZZER, HIGH);
  vTaskDelay(pdMS_TO_TICKS(dureeSec * 1000));
  digitalWrite(BUZZER, LOW);

  // Retour piétons au rouge
  setAllPedestriansRed();
  vTaskDelay(pdMS_TO_TICKS(200));
}

// ──────────────────────────────────────────────────────────────
//  Mesure distance HC-SR04 (parking)
// ──────────────────────────────────────────────────────────────
long mesureDistance(int trigPin, int echoPin) {
  digitalWrite(trigPin, LOW);
  delayMicroseconds(2);
  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(trigPin, LOW);
  long duree = pulseIn(echoPin, HIGH, 30000);
  if (duree == 0) return 999;
  return (duree * 34L) / 2000; // cm
}

// ──────────────────────────────────────────────────────────────
//  Cycle exclusif pour une voie : garantit que les autres restent rouges
//  feuR, feuJ, feuV sont des indices de bit (ex: FEU1_R, FEU1_J, FEU1_V)
// ──────────────────────────────────────────────────────────────
void cycleFeuExclusive(int feuR, int feuJ, int feuV) {
  // limiter TEMPS_PAUSE à 1s
  int pauseSec = TEMPS_PAUSE;
  if (pauseSec > 1) pauseSec = 1;
  if (pauseSec < 0) pauseSec = 0;

  // 1) Forcer toutes les autres voies au rouge
  setAllVehiclesRed();
  vTaskDelay(pdMS_TO_TICKS(100)); // court délai pour stabilité

  // 2) Mettre la voie active au VERT (rouge OFF, vert ON), autres restent rouges
  uint32_t s = readLedsAtomic();
  s &= ~(1UL << feuR);   // rouge OFF pour voie active
  s &= ~(1UL << feuJ);   // jaune OFF
  s |=  (1UL << feuV);   // vert ON
  writeLedsAtomic(s);

  // 3) durée du vert
  vTaskDelay(pdMS_TO_TICKS(TEMPS_VERT * 1000));

  // 4) transition jaune : vert OFF, jaune ON
  s = readLedsAtomic();
  s &= ~(1UL << feuV);
  s |=  (1UL << feuJ);
  writeLedsAtomic(s);

  vTaskDelay(pdMS_TO_TICKS(TEMPS_JAUNE * 1000));

  // 5) fin de phase : jaune OFF, rouge ON
  s = readLedsAtomic();
  s &= ~(1UL << feuJ);
  s |=  (1UL << feuR);
  writeLedsAtomic(s);

  // 6) petite pause (<=1s)
  vTaskDelay(pdMS_TO_TICKS(pauseSec * 1000));
}

// ──────────────────────────────────────────────────────────────
//  TASKS FreeRTOS
// ──────────────────────────────────────────────────────────────

// Task Feux (core 1) : cycle Feu1 -> Feu2 -> Feu3 -> Feu4 -> Piétons
void taskFeux(void *pvParameters) {
  vTaskDelay(pdMS_TO_TICKS(300)); // petit délai au démarrage
  while (1) {
    Serial.println("[FEUX] --- Tour Feu 1 ---");
    cycleFeuExclusive(FEU1_R, FEU1_J, FEU1_V);

    Serial.println("[FEUX] --- Tour Feu 2 ---");
    cycleFeuExclusive(FEU2_R, FEU2_J, FEU2_V);

    Serial.println("[FEUX] --- Tour Feu 3 ---");
    cycleFeuExclusive(FEU3_R, FEU3_J, FEU3_V);

    Serial.println("[FEUX] --- Tour Feu 4 ---");
    cycleFeuExclusive(FEU4_R, FEU4_J, FEU4_V);

    Serial.println("[FEUX] --- Phase pietons ---");
    startPedestrianPhase(TEMPS_PIETON);
  }
}

// Task Parking (core 0)
void taskParking(void *pvParameters) {
  bool barrierOpen = false;
  while (1) {
    long distEntree = mesureDistance(TRIG_ENTREE, ECHO_ENTREE);
    if (distEntree < 20 && placesLibres > 0 && !barrierOpen) {
      placesLibres--;
      barrierOpen = true;
      digitalWrite(RELAIS, HIGH);
      servoBarriere.write(90);
      vTaskDelay(pdMS_TO_TICKS(3000));
      servoBarriere.write(0);
      digitalWrite(RELAIS, LOW);
      barrierOpen = false;
      vTaskDelay(pdMS_TO_TICKS(1000));
    }

    long distSortie = mesureDistance(TRIG_SORTIE, ECHO_SORTIE);
    if (distSortie < 20 && placesLibres < PLACES_MAX) {
      placesLibres++;
      vTaskDelay(pdMS_TO_TICKS(1500));
    }

    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// Task LCD (core 0)
void taskLCD(void *pvParameters) {
  while (1) {
    lcd.setCursor(0, 0);
    if (placesLibres == 0) {
      lcd.print("  PARKING PLEIN ");
    } else {
      lcd.print("  Smart Parking ");
    }
    lcd.setCursor(0, 1);
    lcd.print("Places libres: ");
    lcd.print((int)placesLibres);
    lcd.print(" ");
    vTaskDelay(pdMS_TO_TICKS(800));
  }
}

// ──────────────────────────────────────────────────────────────
//  SETUP
// ──────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  Serial.println("=== Demarrage systeme feux + parking (mapping personnalisé) ===");

  ledsMutex = xSemaphoreCreateMutex();

  // Broches shift register
  pinMode(DATA_PIN,  OUTPUT);
  pinMode(CLOCK_PIN, OUTPUT);
  pinMode(LATCH_PIN, OUTPUT);

  // Buzzer
  pinMode(BUZZER, OUTPUT);
  digitalWrite(BUZZER, LOW);

  // Ultrasons
  pinMode(TRIG_ENTREE, OUTPUT);
  pinMode(ECHO_ENTREE, INPUT);
  pinMode(TRIG_SORTIE, OUTPUT);
  pinMode(ECHO_SORTIE, INPUT);

  // Relais + servo
  pinMode(RELAIS, OUTPUT);
  digitalWrite(RELAIS, LOW);
  servoBarriere.attach(SERVO_PIN);
  servoBarriere.write(0);

  // LCD
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("  Smart Traffic ");
  lcd.setCursor(0, 1);
  lcd.print("   Init...      ");
  delay(1000);

  // INIT SÉCURISÉ : tous véhicules rouges, piétons rouges
  uint32_t initState = 0;
  // véhicules rouges
  initState |= (1UL<<FEU1_R);
  initState |= (1UL<<FEU2_R);
  initState |= (1UL<<FEU3_R);
  initState |= (1UL<<FEU4_R);
  // piétons rouges
  initState |= (1UL<<PIETON_A_R);
  initState |= (1UL<<PIETON_B_R);
  initState |= (1UL<<PIETON_C_R);
  initState |= (1UL<<PIETON_D_R);

  writeLedsAtomic(initState);

  Serial.println("Init OK - tous vehicules rouges, pietons rouges");
  Serial.println("Lancement des taches FreeRTOS...");

  // Lancer les tâches (pinned cores pour stabilité)
  xTaskCreatePinnedToCore(taskFeux,    "Feux",    4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(taskParking, "Parking", 3072, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(taskLCD,     "LCD",     2048, NULL, 1, NULL, 0);
}

void loop() {
  vTaskDelay(portMAX_DELAY); // tout est géré par les tasks
}