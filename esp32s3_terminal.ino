#include <WiFi.h>
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>
#include <addons/RTDBHelper.h>
#include <time.h>

// -------------------- CONFIG WiFi --------------------
const char* WIFI_SSID     = "CNT_GPON_PESANTEZ";
const char* WIFI_PASSWORD = "Lampara2016";

// -------------------- CONFIG Firebase --------------------
const char* API_KEY       = "AIzaSyD9hEtglkx9Mp3YeGx7cRWvHyu_SWNpWvw";
const char* DATABASE_URL  = "https://paneles-edificio-default-rtdb.firebaseio.com";
const char* USER_EMAIL    = "pedro@pesantez.com";
const char* USER_PASSWORD = "123456";

// Objetos Firebase
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

// -------------------- UART (ESP32-S3) --------------------
#define RXD2 18
#define TXD2 17
const unsigned long SERIAL_BAUD = 9600;         // como en tu prueba
const unsigned long WARMUP_READ_MS = 300;       // ventana para leer basura tras 'F'
const unsigned long FRAME_END_TIMEOUT_MS = 800; // máximo esperando el '-' del frame
const unsigned long SERIAL_POLL_INTERVAL_MS = 1000; // cada cuánto pedimos un frame "D"

// -------------------- PINES ENERGÍA --------------------
const int solar = 42;
const int calle = 41;

// -------------------- PINES BOMBAS --------------------
const int bomba01 = 12;
const int bomba02 = 13;
const int bomba03 = 14;
const int bomba04 = 2;

// -------------------- Variables bombas --------------------
bool estadoBomba01 = false;
bool estadoBomba02 = false;
bool estadoBomba03 = false;
bool estadoBomba04 = false;

// -------------------- Variables desde terminal --------------------
int temperatura01 = 0;
int temperatura02 = 0;
int mVBateria01   = 0;
int mVBateria02   = 0;
int mVPaneles01   = 0;
int mVPaneles02   = 0;

// -------------------- Energía --------------------
bool estadoSolar = false;
bool estadoCalle = false;

// Guardar qué bombas estaban activas antes del cambio
bool bombasPrevias[4] = {false, false, false, false};

// ---- flags/tiempos ----
bool bombasDirty = false;
unsigned long lastSyncMs = 0;
const unsigned long SYNC_INTERVAL_MS = 2000;

bool enCambioFuente = false;

unsigned long lastMensajeMs = 0;
const unsigned long INTERVALO_MENSAJE_MS = 120000; // 2 min (ajustable)
int contadorMensajes01 = 1;
int contadorMensajes02 = 1;

// -------------------- Helpers bombas/energía --------------------
void actualizarBombas() {
  if (enCambioFuente) return;

  int activas = (estadoBomba01 ? 1:0) + (estadoBomba02 ? 1:0) + (estadoBomba03 ? 1:0) + (estadoBomba04 ? 1:0);

  if (activas > 2) {
    if (estadoBomba03 && activas > 2) { estadoBomba03 = false; activas--; }
    if (estadoBomba04 && activas > 2) { estadoBomba04 = false; activas--; }
    if (estadoBomba02 && activas > 2) { estadoBomba02 = false; activas--; }
    if (estadoBomba01 && activas > 2) { estadoBomba01 = false; activas--; }
  }

  digitalWrite(bomba01, estadoBomba01 ? HIGH : LOW);
  digitalWrite(bomba02, estadoBomba02 ? HIGH : LOW);
  digitalWrite(bomba03, estadoBomba03 ? HIGH : LOW);
  digitalWrite(bomba04, estadoBomba04 ? HIGH : LOW);

  bombasDirty = true;
}

void cambiarFuenteEnergia(bool usarSolar) {
  enCambioFuente = true;  // BLOQUEAR control de bombas

  // Guardar estado previo de bombas
  bombasPrevias[0] = estadoBomba01;
  bombasPrevias[1] = estadoBomba02;
  bombasPrevias[2] = estadoBomba03;
  bombasPrevias[3] = estadoBomba04;

  // Apagar bombas temporalmente
  estadoBomba01 = estadoBomba02 = estadoBomba03 = estadoBomba04 = false;
  digitalWrite(bomba01, LOW);
  digitalWrite(bomba02, LOW);
  digitalWrite(bomba03, LOW);
  digitalWrite(bomba04, LOW);

  delay(5000); // esperar 5s

  // Cambiar pines según fuente
  if (usarSolar) {
    estadoSolar = true;
    estadoCalle = false;
    digitalWrite(solar, HIGH);
    digitalWrite(calle, LOW);
  } else {
    estadoSolar = false;
    estadoCalle = true;
    digitalWrite(solar, LOW);
    digitalWrite(calle, HIGH);
  }

  delay(10000); // esperar 10s

  // Restaurar bombas previas
  estadoBomba01 = bombasPrevias[0];
  estadoBomba02 = bombasPrevias[1];
  estadoBomba03 = bombasPrevias[2];
  estadoBomba04 = bombasPrevias[3];
  digitalWrite(bomba01, estadoBomba01 ? HIGH : LOW);
  digitalWrite(bomba02, estadoBomba02 ? HIGH : LOW);
  digitalWrite(bomba03, estadoBomba03 ? HIGH : LOW);
  digitalWrite(bomba04, estadoBomba04 ? HIGH : LOW);
  enCambioFuente = false; // DESBLOQUEAR control normal
}

// ---- Lectura de órdenes remotas de bombas ----
void syncBombasDesdeFirebase() {
  if (!Firebase.ready()) return;

  bool n1 = estadoBomba01, n2 = estadoBomba02, n3 = estadoBomba03, n4 = estadoBomba04;

  if (Firebase.RTDB.getBool(&fbdo, "/bombas/grupo01/bomba01")) n1 = fbdo.boolData();
  if (Firebase.RTDB.getBool(&fbdo, "/bombas/grupo01/bomba02")) n2 = fbdo.boolData();
  if (Firebase.RTDB.getBool(&fbdo, "/bombas/grupo02/bomba03")) n3 = fbdo.boolData();
  if (Firebase.RTDB.getBool(&fbdo, "/bombas/grupo02/bomba04")) n4 = fbdo.boolData();

  bool changed = (n1 != estadoBomba01) || (n2 != estadoBomba02) || (n3 != estadoBomba03) || (n4 != estadoBomba04);
  if (changed) {
    estadoBomba01 = n1;
    estadoBomba02 = n2;
    estadoBomba03 = n3;
    estadoBomba04 = n4;
    actualizarBombas(); // aplica regla <= 2 activas
  }
}

// ---- Subidas separadas (paneles, temperaturas, energía) ----
void pushPaneles() {
  if (!Firebase.ready()) return;

  FirebaseJson json01;
  json01.set("VBateria", mVBateria01);
  json01.set("VPaneles", mVPaneles01);
  if (!Firebase.RTDB.setJSON(&fbdo, "/paneles/panel01", &json01))
    Serial.println("Error al subir Panel01: " + fbdo.errorReason());

  FirebaseJson json02;
  json02.set("VBateria", mVBateria02);
  json02.set("VPaneles", mVPaneles02);
  if (!Firebase.RTDB.setJSON(&fbdo, "/paneles/panel02", &json02))
    Serial.println("Error al subir Panel02: " + fbdo.errorReason());
}

void pushTemperaturas() {
  if (!Firebase.ready()) return;

  FirebaseJson g1;
  g1.set("temp01", temperatura01);
  if (!Firebase.RTDB.updateNode(&fbdo, "/bombas/grupo01", &g1))
    Serial.println("Error al subir temp01: " + fbdo.errorReason());

  FirebaseJson g2;
  g2.set("temp02", temperatura02);
  if (!Firebase.RTDB.updateNode(&fbdo, "/bombas/grupo02", &g2))
    Serial.println("Error al subir temp02: " + fbdo.errorReason());
}

void pushEnergia() {
  if (!Firebase.ready()) return;

  FirebaseJson jsonEnergia;
  jsonEnergia.set("solar", estadoSolar);
  jsonEnergia.set("calle", estadoCalle);
  if (!Firebase.RTDB.updateNode(&fbdo, "/bombas/energia", &jsonEnergia))
    Serial.println("Error al subir energia: " + fbdo.errorReason());
}

void pushMensajePaneles() {
  if (!Firebase.ready()) return;

  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    Serial.println("Error al obtener hora");
    return;
  }

  char fecha[12];
  char hora[10];
  strftime(fecha, sizeof(fecha), "%d/%m/%y", &timeinfo);
  strftime(hora, sizeof(hora), "%H:%M", &timeinfo);

  String ruta01 = "/datos/panel01/mensaje" + String(contadorMensajes01);
  FirebaseJson msg01;
  msg01.set("VBateria", mVBateria01);
  msg01.set("VPaneles", mVPaneles01);
  msg01.set("dia", fecha);
  msg01.set("hora", hora);
  if (Firebase.RTDB.setJSON(&fbdo, ruta01.c_str(), &msg01)) {
    Serial.println("Mensaje Panel01 enviado: " + ruta01);
    contadorMensajes01++;
  } else {
    Serial.println("Error Panel01: " + fbdo.errorReason());
  }

  String ruta02 = "/datos/panel02/mensaje" + String(contadorMensajes02);
  FirebaseJson msg02;
  msg02.set("VBateria", mVBateria02);
  msg02.set("VPaneles", mVPaneles02);
  msg02.set("dia", fecha);
  msg02.set("hora", hora);
  if (Firebase.RTDB.setJSON(&fbdo, ruta02.c_str(), &msg02)) {
    Serial.println("Mensaje Panel02 enviado: " + ruta02);
    contadorMensajes02++;
  } else {
    Serial.println("Error Panel02: " + fbdo.errorReason());
  }
}

// -------------------- WiFi --------------------
void setup_WIFI() {
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Conectando a Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    Serial.print(".");
    delay(300);
  }
  Serial.println();
  Serial.print("Conectado con IP: ");
  Serial.println(WiFi.localIP());

  configTime(-5 * 3600, 0, "pool.ntp.org");  // UTC-5 Ecuador
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    Serial.println("Error al obtener hora NTP");
  } else {
    Serial.println(&timeinfo, "Hora sincronizada: %d/%m/%Y %H:%M:%S");
  }
}

// -------------------- Firebase --------------------
void setupFirebase() {
  config.api_key = API_KEY;
  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;
  config.database_url = DATABASE_URL;
  config.token_status_callback = tokenStatusCallback;
  Firebase.reconnectNetwork(true);
  Firebase.begin(&config, &auth);
  Firebase.setDoubleDigits(5);
  config.timeout.serverResponse = 10 * 1000;
  Serial.printf("Firebase Client v%s\n\n", FIREBASE_CLIENT_VERSION);
}

void enviarAFirebase(void *parameter) {
  for (;;) {
    if (Firebase.ready()) {
      syncBombasDesdeFirebase();
      pushPaneles();
      pushTemperaturas();
      pushEnergia();

      if (millis() - lastMensajeMs >= INTERVALO_MENSAJE_MS) {
        pushMensajePaneles();
        lastMensajeMs = millis();
      }
    }
    vTaskDelay(2000 / portTICK_PERIOD_MS);
  }
}

// -------------------- UART helpers --------------------
void uartFlush() {
  while (Serial2.available()) Serial2.read();
}

void uartHandshake() {
  uartFlush();
  Serial2.write('F');            // pedir eco 'O' (con basura)
  unsigned long t0 = millis();
  bool vioO = false;
  while (millis() - t0 < WARMUP_READ_MS) {
    while (Serial2.available()) {
      char c = Serial2.read();
      if (c == 'O') vioO = true;
    }
    delay(1);
  }
  Serial2.write(' ');            // cortar envío remoto
  Serial.printf("[UART] Handshake enviado 'F'. ¿Llegó 'O'? %s\n", vioO ? "Sí" : "No");
}

// Devuelve true si obtuvo un frame completo y parseable
bool solicitarYLeerFrame(int &t1,int &t2,int &b1,int &b2,int &p1,int &p2) {
  // 1) limpiar residuo y pedir frame
  uartFlush();
  Serial2.write('D');

  // 2) leer hasta '-'
  String digits; digits.reserve(64); // concatenación de valores ASCII en 3 dígitos
  unsigned long t0 = millis();
  bool fin = false;
  while (millis() - t0 < FRAME_END_TIMEOUT_MS) {
    while (Serial2.available()) {
      char c = Serial2.read();
      if (c == '-') { fin = true; break; }
      // convertir este byte a su valor numérico (ASCII del byte) y a 3 dígitos
      uint8_t v = (uint8_t)c;
      if (v < 100) digits += (v < 10 ? "00" : "0");
      digits += String((int)v);
    }
    if (fin) break;
    delay(1);
  }

  // 3) mandar espacio para que deje de transmitir
  Serial2.write(' ');

  if (!fin) {
    Serial.println("[UART] Timeout esperando '-'");
    return false;
  }

  // 4) necesitamos al menos 18 dígitos (6 valores x 3 dígitos)
  if (digits.length() < 18) {
    Serial.printf("[UART] Frame corto: %d dígitos\n", digits.length());
    return false;
  }

  // 5) tomar los ÚLTIMOS 18 dígitos por seguridad
  if (digits.length() > 18) {
    digits = digits.substring(digits.length() - 18);
  }

  auto tri = [&](int i)->int {
    int a = digits[i]   - '0';
    int b = digits[i+1] - '0';
    int c = digits[i+2] - '0';
    return a*100 + b*10 + c;
  };

  t1 = tri(0);
  t2 = tri(3);
  b1 = tri(6);
  b2 = tri(9);
  p1 = tri(12);
  p2 = tri(15);

  return true;
}

unsigned long lastSerialPoll = 0;
void actualizarDesdeTerminal() {
  if (millis() - lastSerialPoll < SERIAL_POLL_INTERVAL_MS) return;
  lastSerialPoll = millis();

  int t1,t2,b1,b2,p1,p2;
  if (solicitarYLeerFrame(t1,t2,b1,b2,p1,p2)) {
    temperatura01 = t1;
    temperatura02 = t2;
    mVBateria01   = b1;
    mVBateria02   = b2;
    mVPaneles01   = p1;
    mVPaneles02   = p2;
  } else {
    Serial.println("[UART] Frame inválido o incompleto, se mantienen últimos valores.");
  }
}

// -------------------- SETUP --------------------
void setup() {
  Serial.begin(115200); // Log por USB

  // UART externa por terminal (TX=17, RX=18) a 9600
  Serial2.begin(SERIAL_BAUD, SERIAL_8N1, RXD2, TXD2);

  pinMode(bomba01, OUTPUT);
  pinMode(bomba02, OUTPUT);
  pinMode(bomba03, OUTPUT);
  pinMode(bomba04, OUTPUT);

  pinMode(solar, OUTPUT);
  pinMode(calle, OUTPUT);
  digitalWrite(solar, LOW);
  digitalWrite(calle, LOW);

  // Handshake inicial para "limpiar" y estabilizar la comunicación
  uartHandshake();

  setup_WIFI();
  setupFirebase();

  // Lectura inicial desde terminal para decidir fuente de energía
  for (int i = 0; i < 3; ++i) {
    actualizarDesdeTerminal();
    if (mVBateria02 > 0) break;
    delay(100);
  }

  // Decisión inicial de fuente según Batería 2
  if (mVBateria02 <= 210) {
    cambiarFuenteEnergia(false); // iniciar con calle
  } else if (mVBateria02 >= 230) {
    cambiarFuenteEnergia(true);  // iniciar con solar
  }

  xTaskCreatePinnedToCore(
    enviarAFirebase,    // función de la tarea
    "FirebaseTask",     // nombre de la tarea
    8192,               // stack en bytes
    NULL,               // parámetro
    1,                  // prioridad
    NULL,               // handle
    1                   // core
  );
}

// -------------------- LOOP --------------------
void loop() {
  // Pedimos y actualizamos valores desde terminal periódicamente
  actualizarDesdeTerminal();

  // -------- Lógica de cambio de fuente --------
  if (mVBateria02 <= 210 && estadoSolar) {
    cambiarFuenteEnergia(false); // pasar a calle
  } else if (mVBateria02 >= 230 && estadoCalle) {
    cambiarFuenteEnergia(true);  // pasar a solar
  }

  // Bombas
  actualizarBombas();  // regla de máximo 2 activas

  // -------- Serial debug --------
  Serial.printf("[PANEL01] VBateria:%d | VPaneles:%d\n", mVBateria01, mVPaneles01);
  Serial.printf("[PANEL02] VBateria:%d | VPaneles:%d\n", mVBateria02, mVPaneles02);

  Serial.printf("[BOMBAS] G1: %d %d | Temp01: %d\n", estadoBomba01, estadoBomba02, temperatura01);
  Serial.printf("[BOMBAS] G2: %d %d | Temp02: %d\n", estadoBomba03, estadoBomba04, temperatura02);

  delay(200);
}
