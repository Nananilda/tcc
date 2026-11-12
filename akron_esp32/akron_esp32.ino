/*
 * ÁKRON • Firmware ESP32 (arquivo único, sem config.h)
 * Sensores: DHT11 (temperatura/umidade), UV analógico, qualidade do ar analógico.
 *
 * Requisitos: core "ESP32 Arduino" 3.x e bibliotecas
 *   "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor".
 *
 * Toda a configuração está na seção CONFIGURAÇÃO logo abaixo.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include "DHT.h"

// ============================================================================
//  CONFIGURAÇÃO
// ============================================================================

// Wi-Fi
#define WIFI_SSID   "Codedevs"
#define WIFI_SENHA  "Senai2026"

// API ÁKRON
#define API_URL      "https://athenas.dev.br/akron/api/leituras.php"
#define CHAVE_SENSOR "Athenas_esp32@2026_IOT"

// Validação do certificado HTTPS.
//   false = MODO TESTE: conecta sem validar o certificado (funciona na hora).
//   true  = PRODUÇÃO: valida usando a CA raiz colada em API_ROOT_CA_CERT abaixo.
// Depois que o envio estiver funcionando, cole o certificado e mude para true.
#define VALIDAR_TLS false

// CA raiz (só é usada quando VALIDAR_TLS = true).
// Para a Let's Encrypt, a raiz é a "ISRG Root X1". Cole o PEM entre as linhas
// BEGIN/END. NÃO apague a linha )AKRON_CA" no final.
static const char API_ROOT_CA_CERT[] = R"AKRON_CA(
-----BEGIN CERTIFICATE-----
COLE_AQUI_O_CERTIFICADO_CA_RAIZ_PEM_COMPLETO
-----END CERTIFICATE-----
)AKRON_CA";

// IDs cadastrados no painel ÁKRON
#define ID_SENSOR_TEMPERATURA   12
#define ID_SENSOR_UMIDADE       13
#define ID_SENSOR_UV            14
#define ID_SENSOR_QUALIDADE_AR  15

// Pinos ESP32 DevKit V1
#define DHTPIN          15
#define UV_PIN          34
#define AIR_QUALITY_PIN 35
#define LED_PIN          2

// Intervalos
#define INTERVALO_ENVIO_MS     60000UL
#define INTERVALO_MEDICAO_MS    5000UL

// Conversão do GUVA-S12SD
#define UV_MV_POR_INDICE 100.0f
#define UV_OFFSET_MV       0.0f

// MQ-135: índice relativo, não é AQI oficial.
#define AR_RAW_AR_LIMPO    400
#define AR_RAW_POLUIDO    3000
#define AR_INDICE_MAXIMO  500.0f
#define MQ_AQUECIMENTO_MS 120000UL

// ============================================================================

static_assert(AR_RAW_AR_LIMPO != AR_RAW_POLUIDO, "AR_RAW_AR_LIMPO e AR_RAW_POLUIDO precisam ser diferentes");

#define DHTTYPE DHT11
DHT dht(DHTPIN, DHTTYPE);
NetworkServer server(80);

struct Medicoes {
  float temperatura = NAN;   // °C
  float umidade     = NAN;   // %
  float uv          = NAN;   // índice UV
  float ar          = NAN;   // índice relativo de qualidade do ar
  int   uvMv        = 0;     // mV brutos
  int   arRaw       = 0;     // ADC bruto 0-4095
  unsigned long quando = 0;
  bool  valida      = false;
};
Medicoes med;

unsigned long ultimoMedir = 0;
unsigned long ultimoEnvio = 0;
unsigned long semWifiDesde = 0;
unsigned long ultimaTentativaWifi = 0;

// ============================================================================
//  Wi-Fi
// ============================================================================
void conectarWiFi(unsigned long timeoutMs) {
  Serial.printf("Conectando em %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_SENHA);
  unsigned long inicio = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - inicio < timeoutMs) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("WiFi conectado!");
    Serial.print("Endereço IP do Web Server: ");
    Serial.println(WiFi.localIP());

    // O HTTPS precisa de data/hora corretas.
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    time_t agora = time(nullptr);
    unsigned long inicioNtp = millis();
    while (agora < 1700000000 && millis() - inicioNtp < 12000UL) {
      delay(250);
      agora = time(nullptr);
    }
    if (agora >= 1700000000) Serial.println("[HTTPS] Relógio sincronizado via NTP.");
    else Serial.println("[HTTPS] AVISO: horário NTP indisponível; validação TLS pode falhar.");
  } else {
    Serial.println("WiFi indisponível por enquanto; seguirá tentando em segundo plano.");
  }
}

void manterWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    semWifiDesde = 0;
    return;
  }
  unsigned long agora = millis();
  if (semWifiDesde == 0) semWifiDesde = agora;
  if (agora - ultimaTentativaWifi > 10000UL) {
    ultimaTentativaWifi = agora;
    Serial.println("WiFi caiu. Reconectando...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_SENHA);
  }
  if (agora - semWifiDesde > 300000UL) {  // 5 min offline
    Serial.println("Sem WiFi há 5 min. Reiniciando...");
    delay(200);
    ESP.restart();
  }
}

// ============================================================================
//  Leitura e conversão dos sensores
// ============================================================================
int mediaRaw(int pino, int amostras = 16) {
  long soma = 0;
  for (int i = 0; i < amostras; i++) {
    soma += analogRead(pino);
    delay(2);
  }
  return (int)(soma / amostras);
}

int mediaMilivolts(int pino, int amostras = 16) {
  long soma = 0;
  for (int i = 0; i < amostras; i++) {
    soma += analogReadMilliVolts(pino);
    delay(2);
  }
  return (int)(soma / amostras);
}

float calcularUV(int milivolts) {
  float indice = ((float)milivolts - UV_OFFSET_MV) / UV_MV_POR_INDICE;
  if (indice < 0.0f) indice = 0.0f;
  return roundf(indice * 10.0f) / 10.0f;
}

float calcularQualidadeAr(int raw) {
  float t = (float)(raw - AR_RAW_AR_LIMPO) / (float)(AR_RAW_POLUIDO - AR_RAW_AR_LIMPO);
  if (t < 0.0f) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  return roundf(t * AR_INDICE_MAXIMO);
}

bool lerDHT(float &temp, float &umid) {
  for (int tentativa = 0; tentativa < 2; tentativa++) {
    float u = dht.readHumidity();
    float t = dht.readTemperature();
    if (!isnan(u) && !isnan(t) && u >= 0.0f && u <= 100.0f && t > -40.0f && t < 80.0f) {
      umid = u;
      temp = t;
      return true;
    }
    if (tentativa == 0) delay(2100);
  }
  return false;
}

void medirTudo() {
  float t, u;
  bool dhtOk = lerDHT(t, u);

  med.uvMv  = mediaMilivolts(UV_PIN);
  med.arRaw = mediaRaw(AIR_QUALITY_PIN);

  med.temperatura = dhtOk ? t : NAN;
  med.umidade     = dhtOk ? u : NAN;
  med.uv          = calcularUV(med.uvMv);
  med.ar          = calcularQualidadeAr(med.arRaw);
  med.quando      = millis();
  med.valida      = true;

  Serial.printf("[medição] T=%s °C | U=%s %% | UV=%.1f (%d mV) | Ar=%.0f (bruto %d)\n",
                dhtOk ? String(t, 1).c_str() : "ERRO",
                dhtOk ? String(u, 1).c_str() : "ERRO",
                med.uv, med.uvMv, med.ar, med.arRaw);
}

// ============================================================================
//  Envio ao ÁKRON
// ============================================================================
bool configuracaoPendente() {
  if (!String(API_URL).startsWith("https://")) return true;
  if (strlen(CHAVE_SENSOR) < 16) return true;
#if VALIDAR_TLS
  if (strlen(API_ROOT_CA_CERT) < 100) return true;
  if (strstr(API_ROOT_CA_CERT, "COLE_AQUI") != nullptr) return true;
#endif
  return false;
}

// Retorna true somente se o servidor respondeu HTTP 200 com "sucesso":true.
bool enviarLeitura(const char *nome, int sensorId, float valor) {
  if (WiFi.status() != WL_CONNECTED) return false;

  String corpo = "{\"sensor_id\":" + String(sensorId) + ",\"valor\":" + String(valor, 2) + "}";

  for (int tentativa = 1; tentativa <= 2; tentativa++) {
    WiFiClientSecure clienteSeguro;
#if VALIDAR_TLS
    clienteSeguro.setCACert(API_ROOT_CA_CERT);
#else
    clienteSeguro.setInsecure();   // MODO TESTE: não valida o certificado
#endif

    HTTPClient http;
    if (!http.begin(clienteSeguro, API_URL)) {
      Serial.printf("[envio] %s: URL inválida\n", nome);
      return false;
    }

    http.setConnectTimeout(5000);
    http.setTimeout(5000);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-Chave-Sensor", CHAVE_SENSOR);

    int codigo = http.POST(corpo);

    if (codigo == 200) {
      String resposta = http.getString();
      bool confirmado = resposta.indexOf("\"sucesso\":true") >= 0 ||
                        resposta.indexOf("\"sucesso\": true") >= 0;
      http.end();
      if (confirmado) {
        Serial.printf("[envio] %s = %.2f  ->  OK (API confirmou gravação)\n", nome, valor);
        return true;
      }
      Serial.printf("[envio] %s: HTTP 200 sem confirmação JSON: %s\n",
                    nome, resposta.substring(0, 180).c_str());
      return false;
    }

    if (codigo > 0) {
      String resposta = http.getString();
      if (resposta.length() > 200) resposta = resposta.substring(0, 200);
      Serial.printf("[envio] %s: HTTP %d  %s\n", nome, codigo, resposta.c_str());
      if (codigo == 401 || codigo == 403)
        Serial.println("        -> chave recusada: confira CHAVE_SENSOR e 'chave_sensores' no servidor.");
      else if (codigo == 301 || codigo == 302 || codigo == 307 || codigo == 308)
        Serial.println("        -> o servidor redirecionou: use o endereço final em API_URL.");
      else if (codigo == 422)
        Serial.println("        -> recusado: confira o ID do sensor, se ele e o estoque estão ATIVOS e se o tipo bate.");
      http.end();
      return false;
    }

    Serial.printf("[envio] %s: falha de conexão (%s)%s\n", nome,
                  HTTPClient::errorToString(codigo).c_str(),
                  tentativa < 2 ? ", tentando novamente..." : "");
    http.end();
    delay(500);
  }
  return false;
}

void enviarTudo() {
  if (configuracaoPendente()) {
    Serial.println("[envio] configuração incompleta (API_URL, CHAVE_SENSOR ou certificado). Nada enviado.");
    return;
  }
  if (!med.valida || millis() - med.quando > 30000UL) {
    Serial.println("[envio] sem medição recente; pulando este ciclo.");
    return;
  }

  int ok = 0, total = 0;

  if (!isnan(med.temperatura)) { total++; ok += enviarLeitura("temperatura", ID_SENSOR_TEMPERATURA, med.temperatura); }
  else Serial.println("[envio] temperatura: DHT11 sem leitura válida, não enviada.");

  if (!isnan(med.umidade)) { total++; ok += enviarLeitura("umidade", ID_SENSOR_UMIDADE, med.umidade); }
  else Serial.println("[envio] umidade: DHT11 sem leitura válida, não enviada.");

  total++; ok += enviarLeitura("uv", ID_SENSOR_UV, med.uv);

  if (millis() >= MQ_AQUECIMENTO_MS) {
    total++; ok += enviarLeitura("qualidade_ar", ID_SENSOR_QUALIDADE_AR, med.ar);
  } else {
    Serial.printf("[envio] qualidade_ar: sensor aquecendo (faltam %lu s), não enviada.\n",
                  (MQ_AQUECIMENTO_MS - millis()) / 1000UL);
  }

  Serial.printf("[envio] ciclo concluído: %d/%d leituras aceitas.\n", ok, total);
}

// ============================================================================
//  Página local
// ============================================================================
void atenderClienteWeb() {
  NetworkClient client = server.accept();
  if (!client) return;

  String currentLine = "";
  unsigned long inicio = millis();

  while (client.connected() && millis() - inicio < 3000UL) {
    if (!client.available()) {
      delay(1);
      continue;
    }
    char c = client.read();

    if (c == '\n') {
      if (currentLine.length() == 0) {
        client.println("HTTP/1.1 200 OK");
        client.println("Content-type:text/html; charset=utf-8");
        client.println("Connection: close");
        client.println();

        client.println("<!DOCTYPE html><html>");
        client.println("<head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">");
        client.println("<style>body{font-family: Arial; text-align: center; margin-top: 30px;}");
        client.println(".btn{display: inline-block; padding: 10px 20px; font-size: 18px; margin: 10px; cursor: pointer; text-decoration: none; color: white; border-radius: 5px;}");
        client.println(".on{background-color: #4CAF50;} .off{background-color: #f44336;}</style></head>");
        client.println("<body>");
        client.println("<h1>ESP32 - Monitoramento e Controle</h1>");

        client.println("<h3>DHT11 (GPIO " + String(DHTPIN) + ")</h3>");
        if (isnan(med.umidade) || isnan(med.temperatura)) {
          client.println("<p style=\"color:red;\">Erro ao ler dados do sensor DHT11!</p>");
        } else {
          client.println("<p><b>Temperatura:</b> " + String(med.temperatura, 1) + " &deg;C</p>");
          client.println("<p><b>Umidade:</b> " + String(med.umidade, 1) + " %</p>");
        }
        client.println("<hr style=\"width:50%;\">");

        client.println("<h3>Sensor UV (GPIO " + String(UV_PIN) + ")</h3>");
        client.println("<p><b>&Iacute;ndice UV:</b> " + String(med.uv, 1) + " (" + String(med.uvMv) + " mV)</p>");
        client.println("<hr style=\"width:50%;\">");

        client.println("<h3>Qualidade do Ar (GPIO " + String(AIR_QUALITY_PIN) + ")</h3>");
        client.println("<p><b>&Iacute;ndice relativo:</b> " + String(med.ar, 0) + " (bruto " + String(med.arRaw) + ")</p>");
        if (millis() < MQ_AQUECIMENTO_MS) client.println("<p style=\"color:#b36b00;\">Sensor aquecendo; valor ainda inst&aacute;vel.</p>");
        client.println("<hr style=\"width:50%;\">");

        client.println("<p><b>Controle do LED (GPIO " + String(LED_PIN) + "):</b></p>");
        client.println("<a href=\"/H\" class=\"btn on\">Ligar LED</a>");
        client.println("<a href=\"/L\" class=\"btn off\">Desligar LED</a>");
        client.println("</body></html>");
        client.println();
        break;
      } else {
        if (currentLine.startsWith("GET /H ")) digitalWrite(LED_PIN, HIGH);
        if (currentLine.startsWith("GET /L ")) digitalWrite(LED_PIN, LOW);
        currentLine = "";
      }
    } else if (c != '\r') {
      currentLine += c;
    }
  }
  client.stop();
}

// ============================================================================
void setup() {
  Serial.begin(115200);
  delay(300);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  pinMode(UV_PIN, INPUT);
  pinMode(AIR_QUALITY_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(UV_PIN, ADC_11db);
  analogSetPinAttenuation(AIR_QUALITY_PIN, ADC_11db);

  dht.begin();
  delay(2000);

  conectarWiFi(20000UL);
  server.begin();

#if !VALIDAR_TLS
  Serial.println("AVISO: VALIDAR_TLS = false (modo teste, certificado não validado).");
#endif
  if (configuracaoPendente())
    Serial.println("ATENÇÃO: revise API_URL, CHAVE_SENSOR e o certificado na seção CONFIGURAÇÃO.");

  medirTudo();
  ultimoMedir = millis();
  ultimoEnvio = millis();
  enviarTudo();
}

void loop() {
  manterWiFi();
  atenderClienteWeb();

  unsigned long agora = millis();

  if (agora - ultimoMedir >= INTERVALO_MEDICAO_MS) {
    ultimoMedir = agora;
    medirTudo();
  }

  if (agora - ultimoEnvio >= INTERVALO_ENVIO_MS) {
    ultimoEnvio = agora;
    enviarTudo();
  }
}
