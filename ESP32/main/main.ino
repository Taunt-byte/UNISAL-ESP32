/*
 * =====================================================================
 *  ESTAÇÃO METEOROLÓGICA COM ENVIO PARA O THINGSPEAK
 * =====================================================================
 *  Hardware:
 *    - ESP32 WROOM-32D (DevKit)
 *    - AHT21  (temperatura e umidade)     I2C 0x38
 *    - BMP180 (pressão e temperatura)     I2C 0x77
 *    - OLED SSD1306 128x64                I2C 0x3C
 *    - LDR no GPIO 34 (divisor com resistor de 10 kΩ para o GND)
 *
 *  Funcionamento:
 *    - Lê os sensores a cada 2 segundos e mostra tudo no display.
 *    - Guarda a pressão a cada 5 minutos na memória não volátil (NVS)
 *      e calcula a tendência do tempo pela variação em 3 horas.
 *    - Envia os dados ao ThingSpeak a cada INTERVALO_ENVIO_MIN minutos:
 *        field1 = temperatura (°C)
 *        field2 = umidade (%)
 *        field3 = pressão (hPa)
 *        field4 = luminosidade (%)
 *        field5 = variação de pressão em 3 h (hPa)
 *    - Se um sensor falhar, mostra o erro no display e tenta de novo.
 *
 *  Bibliotecas (Gerenciador de Bibliotecas da Arduino IDE):
 *    - Adafruit AHTX0
 *    - Adafruit BMP085 Library  (serve para o BMP180)
 *    - Adafruit SSD1306
 *    - Adafruit GFX Library
 *    - Adafruit Unified Sensor
 *    (WiFi, HTTPClient, Preferences, Wire e time vêm com o pacote ESP32)
 * =====================================================================
 */

#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <time.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_AHTX0.h>
#include <Adafruit_BMP085.h>

// =====================================================================
//  CONFIGURAÇÕES DO USUÁRIO
// =====================================================================

const char* WIFI_SSID      = "SEU_WIFI";
const char* WIFI_SENHA     = "SUA_SENHA";
const char* THINGSPEAK_KEY = "SUA_WRITE_API_KEY";   // só a chave, sem o endereço

const char* CIDADE         = "Potim";
#define FUSO_BRASIL        "<-03>3"                 // Brasília, UTC-3
#define SERVIDOR_NTP       "pool.ntp.org"

// =====================================================================
//  HARDWARE
// =====================================================================

#define OLED_W      128
#define OLED_H      64
#define OLED_RESET  -1
#define OLED_ADDR   0x3C

#define SDA_PIN     21
#define SCL_PIN     22
#define LDR_PIN     34          // entrada analógica que funciona com Wi-Fi ligado

// =====================================================================
//  INTERVALOS
// =====================================================================

#define INTERVALO_LEITURA_MS   2000UL
#define INTERVALO_TELA_MS      1000UL
#define INTERVALO_HIST_MIN     5             // amostra de pressão a cada 5 min
#define HIST_SIZE              36            // 36 x 5 min = 3 horas
#define INTERVALO_ENVIO_MIN    5             // envio ao ThingSpeak (mínimo 15 s no plano gratuito)
#define TENTATIVA_SENSOR_MS    5000UL
#define TENTATIVA_WIFI_MS      60000UL

// =====================================================================
//  OBJETOS E ESTADO
// =====================================================================

Adafruit_SSD1306 display(OLED_W, OLED_H, &Wire, OLED_RESET);
Adafruit_AHTX0   aht;
Adafruit_BMP085  bmp;
Preferences      prefs;

bool  ahtOK = false;         // AHT21 inicializado
bool  bmpOK = false;         // BMP180 inicializado

float temperatura = NAN;     // °C (AHT21)
float umidade     = NAN;     // %  (AHT21)
float pressao     = NAN;     // hPa (BMP180)
int   luz         = 0;       // %  (LDR)
float variacao3h  = 0;       // hPa

char  statusEnvio[22] = "Aguardando envio";

unsigned long tLeitura = 0, tTela = 0, tHist = 0, tEnvio = 0;
unsigned long tSensor = 0, tWiFi = 0;

// =====================================================================
//  HISTÓRICO DE PRESSÃO (NVS)
// =====================================================================

float lerHistorico(int i) {
  char chave[8];
  snprintf(chave, sizeof(chave), "p%d", i);
  return prefs.getFloat(chave, 0.0f);
}

void gravarHistorico(int i, float valor) {
  char chave[8];
  snprintf(chave, sizeof(chave), "p%d", i);
  prefs.putFloat(chave, valor);
}

// Guarda a pressão atual no buffer circular de 3 horas
void registrarHistorico(float p) {
  int idx   = prefs.getInt("idx", 0);
  int count = prefs.getInt("count", 0);

  if (count == 0) {
    for (int i = 0; i < HIST_SIZE; i++) gravarHistorico(i, p);
    count = 1;
    idx   = 1;
  } else {
    gravarHistorico(idx, p);
    idx = (idx + 1) % HIST_SIZE;
    if (count < HIST_SIZE) count++;
  }
  prefs.putInt("idx", idx);
  prefs.putInt("count", count);
}

// Variação entre a pressão atual e a amostra mais antiga do histórico
void calcularVariacao() {
  int idx   = prefs.getInt("idx", 0);
  int count = prefs.getInt("count", 0);
  if (count == 0 || isnan(pressao)) {
    variacao3h = 0;
    return;
  }
  float antiga = (count < HIST_SIZE) ? lerHistorico(0) : lerHistorico(idx);
  variacao3h = pressao - antiga;
}

// Classifica a tendência pela variação de pressão em 3 horas
const char* tendencia(float dp) {
  if (dp >=  1.5) return "Melhorando";
  if (dp >=  0.5) return "Estavel+";
  if (dp >  -0.5) return "Estavel";
  if (dp >  -1.5) return "Instavel";
  return "Chuva";
}

// =====================================================================
//  SENSORES
// =====================================================================

// Tenta inicializar os sensores que ainda não responderam
void iniciarSensores() {
  if (!ahtOK) {
    ahtOK = aht.begin();
    Serial.println(ahtOK ? "AHT21 encontrado." : "AHT21 nao encontrado.");
  }
  if (!bmpOK) {
    bmpOK = bmp.begin();
    Serial.println(bmpOK ? "BMP180 encontrado." : "BMP180 nao encontrado.");
  }
}

// Lê todos os sensores. Uma leitura inválida marca o sensor para nova tentativa.
void lerSensores() {
  if (ahtOK) {
    sensors_event_t h, t;
    if (aht.getEvent(&h, &t) && !isnan(t.temperature)) {
      temperatura = t.temperature;
      umidade     = h.relative_humidity;
    } else {
      ahtOK = false;
      temperatura = umidade = NAN;
    }
  }

  if (bmpOK) {
    float p = bmp.readPressure() / 100.0F;    // Pa -> hPa
    if (p > 300 && p < 1100) {                // faixa plausível
      pressao = p;
    } else {
      bmpOK = false;
      pressao = NAN;
    }
  }

  // LDR: 0 (escuro) a 4095 (muita luz), convertido para porcentagem
  luz = map(analogRead(LDR_PIN), 0, 4095, 0, 100);

  calcularVariacao();

  Serial.printf("T=%.1f C  U=%.0f %%  P=%.1f hPa  Luz=%d %%  Var=%.1f\n",
                temperatura, umidade, pressao, luz, variacao3h);
}

// =====================================================================
//  WI-FI E THINGSPEAK
// =====================================================================

// Tenta conectar ao Wi-Fi por até 15 segundos
bool conectarWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_SENHA);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);   // reduz os picos de consumo (evita brownout)

  unsigned long inicio = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - inicio < 15000) {
    delay(250);
  }
  return WiFi.status() == WL_CONNECTED;
}

// Envia as leituras válidas ao ThingSpeak. Campos sem leitura são omitidos.
void enviarThingSpeak() {
  if (WiFi.status() != WL_CONNECTED) {
    strcpy(statusEnvio, "Sem Wi-Fi");
    return;
  }

  String url = "http://api.thingspeak.com/update?api_key=";
  url += THINGSPEAK_KEY;
  if (!isnan(temperatura)) url += "&field1=" + String(temperatura, 1);
  if (!isnan(umidade))     url += "&field2=" + String(umidade, 0);
  if (!isnan(pressao))     url += "&field3=" + String(pressao, 1);
  url += "&field4=" + String(luz);
  if (!isnan(pressao))     url += "&field5=" + String(variacao3h, 2);

  HTTPClient http;
  http.begin(url);
  int codigo = http.GET();
  String resposta = http.getString();   // número da entrada; "0" indica recusa
  http.end();

  Serial.printf("ThingSpeak: HTTP %d, resposta %s\n", codigo, resposta.c_str());

  struct tm agora;
  if (codigo == 200 && resposta.toInt() > 0 && getLocalTime(&agora, 10)) {
    strftime(statusEnvio, sizeof(statusEnvio), "Enviado %H:%M", &agora);
  } else if (codigo == 200) {
    strcpy(statusEnvio, "Envio recusado");
  } else {
    strcpy(statusEnvio, "Falha no envio");
  }
}

// =====================================================================
//  TELA (128x64)
// =====================================================================
//  y=0   cidade, data e hora
//  y=12  temperatura e umidade
//  y=22  pressão
//  y=32  luminosidade
//  y=44  tendência ou erro de sensor
//  y=56  status do envio ao site
// =====================================================================

void atualizarTela() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);

  // Linha 1: cidade, data e hora
  display.setCursor(0, 0);
  display.print(CIDADE);
  display.print(" ");
  struct tm agora;
  if (getLocalTime(&agora, 10)) {
    char buf[16];
    strftime(buf, sizeof(buf), "%d/%m %H:%M", &agora);
    display.print(buf);
  } else {
    display.print("--/-- --:--");
  }
  display.drawLine(0, 9, 127, 9, SSD1306_WHITE);

  // Temperatura e umidade
  display.setCursor(0, 12);
  display.print("Temp ");
  if (isnan(temperatura)) display.print("--");
  else { display.print(temperatura, 1); display.write(247); display.print("C"); }
  display.print("  Umid ");
  if (isnan(umidade)) display.print("--");
  else { display.print(umidade, 0); display.print("%"); }

  // Pressão
  display.setCursor(0, 22);
  display.print("Pressao ");
  if (isnan(pressao)) display.print("--");
  else { display.print(pressao, 1); display.print(" hPa"); }

  // Luminosidade
  display.setCursor(0, 32);
  display.print("Luz ");
  display.print(luz);
  display.print("%");

  display.drawLine(0, 41, 127, 41, SSD1306_WHITE);

  // Tendência ou erro de sensor
  display.setCursor(0, 44);
  if (!ahtOK && !bmpOK)      display.print("ERRO: AHT21 e BMP180");
  else if (!ahtOK)           display.print("ERRO: sensor AHT21");
  else if (!bmpOK)           display.print("ERRO: sensor BMP180");
  else { display.print("Tendencia: "); display.print(tendencia(variacao3h)); }

  // Status do envio
  display.setCursor(0, 56);
  display.print(statusEnvio);

  display.display();
}

// =====================================================================
//  INICIALIZAÇÃO
// =====================================================================

void setup() {
  Serial.begin(115200);
  delay(100);

  Wire.begin(SDA_PIN, SCL_PIN);

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("OLED nao encontrado.");
    while (true) delay(1000);
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(16, 28);
  display.print("Estacao iniciando");
  display.display();

  prefs.begin("estacao", false);
  iniciarSensores();

  if (conectarWiFi()) Serial.println("Wi-Fi conectado.");
  else                Serial.println("Wi-Fi nao conectou. Nova tentativa em 60 s.");
  configTzTime(FUSO_BRASIL, SERVIDOR_NTP);

  lerSensores();
  if (!isnan(pressao)) registrarHistorico(pressao);

  unsigned long agora = millis();
  tLeitura = tTela = tHist = tSensor = tWiFi = agora;
  tEnvio = agora - INTERVALO_ENVIO_MIN * 60000UL + 20000UL;   // primeiro envio em ~20 s
}

// =====================================================================
//  LOOP
// =====================================================================

void loop() {
  unsigned long agora = millis();

  // Tenta de novo os sensores que não responderam
  if ((!ahtOK || !bmpOK) && agora - tSensor >= TENTATIVA_SENSOR_MS) {
    tSensor = agora;
    iniciarSensores();
  }

  // Leitura dos sensores
  if (agora - tLeitura >= INTERVALO_LEITURA_MS) {
    tLeitura = agora;
    lerSensores();
  }

  // Histórico de pressão
  if (!isnan(pressao) && agora - tHist >= INTERVALO_HIST_MIN * 60000UL) {
    tHist = agora;
    registrarHistorico(pressao);
    calcularVariacao();
  }

  // Envio ao ThingSpeak
  if (agora - tEnvio >= INTERVALO_ENVIO_MIN * 60000UL) {
    tEnvio = agora;
    enviarThingSpeak();
  }

  // Reconexão do Wi-Fi
  if (WiFi.status() != WL_CONNECTED && agora - tWiFi >= TENTATIVA_WIFI_MS) {
    tWiFi = agora;
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_SENHA);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
  }

  // Display
  if (agora - tTela >= INTERVALO_TELA_MS) {
    tTela = agora;
    atualizarTela();
  }
}