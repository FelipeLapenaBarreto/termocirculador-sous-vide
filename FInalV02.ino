#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <BluetoothSerial.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>

// Interface Bluetooth Serial usada pelo aplicativo antigo ou por testes diretos.
// A classe disponibiliza uma porta serie virtual pelo perfil SPP do ESP32.
BluetoothSerial SerialBT;
const char *BT_DEVICE_NAME = "Modulo Sous Vide";

// Servidor web HTTP na porta 80 e armazenamento nao volatil das credenciais Wi-Fi.
WebServer server(80);
Preferences preferences;

// GPIO 4: barramento OneWire compartilhado pelos sensores DS18B20.
// GPIO 2: sinal de controle conectado ao optoacoplador MOC3031.
constexpr uint8_t ONE_WIRE_BUS = 4;
constexpr uint8_t OPTOCOUPLER_PIN = 2;

// Limites operacionais e histerese do aquecedor.
// HEATER_LIMIT_C protege a bomba difusora e trava o aquecedor em 80 C.
constexpr float MIN_SETPOINT_C = 40.0f;
constexpr float HEATER_LIMIT_C = 80.0f;
constexpr float MAX_SETPOINT_C = HEATER_LIMIT_C;
constexpr float MAX_VALID_TEMP_C = 125.0f;
constexpr float MIN_VALID_TEMP_C = -10.0f;
constexpr float HYSTERESIS_C = 0.10f;
constexpr uint8_t MAX_SENSORS = 20;
constexpr uint32_t MAX_DURATION_SECONDS = 3UL * 24UL * 60UL * 60UL;

// Intervalos usados por millis() para manter o loop principal nao bloqueante.
constexpr uint32_t SENSOR_INTERVAL_MS = 1000;
constexpr uint32_t SENSOR_TIMEOUT_MS = 5000;
constexpr uint32_t STATUS_INTERVAL_MS = 5000;
constexpr uint32_t BT_READ_INTERVAL_MS = 20;

OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);

struct SystemState {
  // Estado operacional visivel pela interface web e pelo monitor serial.
  bool running = false;
  bool heaterEnabled = false;
  bool sensorsHealthy = false;
  bool emergencyStop = false;

  // Valores configurados e resultados mais recentes das medicoes.
  float setpointC = 60.0f;
  float heaterTemperatureC = DEVICE_DISCONNECTED_C;
  uint32_t remainingSeconds = 0;
  uint32_t configuredSeconds = 0;
  uint32_t startedAtMs = 0;
  uint32_t lastSensorMs = 0;
};

SystemState state;

// Leituras e enderecos ROM individuais, preservados para envio as aplicacoes.
// No prototipo atual, o sensor de indice 4 mede a resistencia.
float sensorTemperatures[MAX_SENSORS];
bool sensorTemperatureValid[MAX_SENSORS];
DeviceAddress sensorAddresses[MAX_SENSORS];
bool sensorAddressValid[MAX_SENSORS];
uint8_t sensorCount = 0;

String buildStatusJson();

void setHeater(bool enabled) {
  // Uma ou mais condicoes de seguranca invalidam o pedido de ligamento.
  enabled = enabled && state.running && state.sensorsHealthy &&
            !state.emergencyStop;

  static bool pinInitialized = false;
  if (!pinInitialized) {
    pinMode(OPTOCOUPLER_PIN, OUTPUT);
    pinInitialized = true;
  }

  if (state.heaterEnabled != enabled) {
    state.heaterEnabled = enabled;
  }

  digitalWrite(OPTOCOUPLER_PIN, enabled ? HIGH : LOW);
}

void stopSystem(const char *reason) {
  // Centraliza a parada para garantir que o aquecedor seja desligado em todos os casos.
  state.running = false;
  state.remainingSeconds = 0;
  setHeater(false);
  Serial.printf("Sistema parado: %s\n", reason);
}

bool startSystem(float setpointC, uint64_t requestedDurationSeconds) {
  // Nunca permite iniciar um ciclo sem sensor valido ou apos uma parada de emergencia.
  if (!state.sensorsHealthy) {
    Serial.println("Ciclo recusado: sensores nao validados.");
    return false;
  }
  if (state.emergencyStop) {
    Serial.println("Ciclo recusado: reinicializacao de seguranca necessaria.");
    return false;
  }
  if (requestedDurationSeconds == 0) {
    Serial.println("Duracao invalida.");
    return false;
  }
  if (setpointC < MIN_SETPOINT_C || setpointC > MAX_SETPOINT_C) {
    Serial.printf("Temperatura fora do limite: %.1f C\n", setpointC);
    return false;
  }

  const uint32_t durationSeconds =
      requestedDurationSeconds > MAX_DURATION_SECONDS
          ? MAX_DURATION_SECONDS
          : (uint32_t)requestedDurationSeconds;
  if (requestedDurationSeconds > MAX_DURATION_SECONDS) {
    Serial.println("Duracao limitada ao maximo de 3 dias.");
  }

  state.setpointC = setpointC;
  state.configuredSeconds = durationSeconds;
  state.remainingSeconds = durationSeconds;
  state.startedAtMs = millis();
  state.running = true;
  Serial.printf("Ciclo iniciado: %.1f C por %lu segundos\n",
                setpointC, (unsigned long)durationSeconds);
  return true;
}

void updateTimer() {
  // Usa elapsed time em vez de esperas com delay(), permitindo manter sensores e Wi-Fi ativos.
  if (!state.running) {
    return;
  }

  const uint32_t elapsed = (millis() - state.startedAtMs) / 1000UL;
  if (elapsed >= state.configuredSeconds) {
    stopSystem("tempo finalizado");
    return;
  }

  state.remainingSeconds = state.configuredSeconds - elapsed;
}

void requestTemperatures() {
  // Configuracao para nao bloquear o loop enquanto o DS18B20 converte a temperatura.
  sensors.setWaitForConversion(false);
  sensors.requestTemperatures();
}

void readTemperatures() {
  // Mantem todas as leituras separadas; valores ausentes continuam no vetor como invalidos.
  state.heaterTemperatureC = DEVICE_DISCONNECTED_C;
  const uint8_t found = sensors.getDeviceCount();
  sensorCount = found < MAX_SENSORS ? found : MAX_SENSORS;

  for (uint8_t i = 0; i < sensorCount; i++) {
    sensorAddressValid[i] = sensors.getAddress(sensorAddresses[i], i);
    sensorTemperatureValid[i] = false;
    sensorTemperatures[i] = DEVICE_DISCONNECTED_C;

    if (!sensorAddressValid[i]) {
      continue;
    }

    const float celsius = sensors.getTempC(sensorAddresses[i]);
    if (celsius > MIN_VALID_TEMP_C && celsius < MAX_VALID_TEMP_C) {
      sensorTemperatures[i] = celsius;
      sensorTemperatureValid[i] = true;

      // Na ordem atual do barramento, o indice 4 identifica o sensor da resistencia.
      if (i == 4) {
        state.heaterTemperatureC = celsius;
      }
    }
  }

  state.lastSensorMs = millis();
  if (state.heaterTemperatureC == DEVICE_DISCONNECTED_C) {
    state.sensorsHealthy = false;
    state.emergencyStop = true;
    stopSystem("sensor da resistencia desconectado");
    return;
  }

  if (state.heaterTemperatureC >= HEATER_LIMIT_C) {
    // Limite fisico de protecao da bomba difusora.
    state.sensorsHealthy = false;
    state.emergencyStop = true;
    stopSystem("temperatura critica");
    return;
  }

  state.sensorsHealthy = true;

  // Histerese evita chaveamentos frequentes perto da temperatura configurada.
  if (state.running) {
    if (state.heaterTemperatureC >= state.setpointC + HYSTERESIS_C) {
      setHeater(false);
    } else if (state.heaterTemperatureC <= state.setpointC - HYSTERESIS_C) {
      setHeater(true);
    }
  } else {
    setHeater(false);
  }
}

void processCommand(const String &line) {
  // Remove espacos externos e interpreta os comandos recebidos por Bluetooth.
  String command = line;
  command.trim();

  if (command.equalsIgnoreCase("STOP")) {
    stopSystem("comando remoto");
    return;
  }

  if (command.equalsIgnoreCase("RESET")) {
    if (state.sensorsHealthy) {
      state.emergencyStop = false;
      Serial.println("Parada de emergencia resetada.");
    } else {
      Serial.println("Reset recusado: sensores nao validados.");
    }
    return;
  }

  if (command.equalsIgnoreCase("STATUS")) {
    const String json = buildStatusJson();
    Serial.println(json);
    SerialBT.println(json);
    return;
  }

  String payload = command;
  if (payload.startsWith("<") && payload.endsWith(">")) {
    // Remove os delimitadores opcionais do comando "<SET,temperatura_C,duracao_s>".
    payload = payload.substring(1, payload.length() - 1);
  }

  int separator = payload.indexOf(',');
  if (separator < 0) {
    Serial.println("Comando invalido. Use <SET,temperatura_C,duracao_s>.");
    return;
  }

  String first = payload.substring(0, separator);
  String second = payload.substring(separator + 1);
  first.trim();
  second.trim();
  first.toUpperCase();

  if (first != "SET") {
    Serial.println("Comando invalido. Use <SET,temperatura_C,duracao_s>.");
    return;
  }

  // Formato aceito: "<SET,temperatura_em_C,duracao_em_segundos>".
  int durationSeparator = second.indexOf(',');
  if (durationSeparator < 0) {
    Serial.println("Comando SET invalido. Use <SET,temperatura_C,duracao_s>.");
    return;
  }

  const float setpoint = second.substring(0, durationSeparator).toFloat();
  const long requestedSeconds =
      second.substring(durationSeparator + 1).toInt();
  if (requestedSeconds <= 0) {
    Serial.println("Duracao invalida.");
    return;
  }
  startSystem(setpoint, (uint64_t)requestedSeconds);
}

void readBluetooth() {
  // Monta linhas a partir dos caracteres recebidos e limita o tamanho para 64 caracteres.
  static String line;

  while (SerialBT.available()) {
    char c = (char)SerialBT.read();
    if (c == '\n' || c == '\r') {
      if (line.length() > 0) {
        processCommand(line);
        line = "";
      }
    } else if (line.length() < 64) {
      line += c;
    } else {
      line = "";
    }
  }
}

String htmlPage() {
  // Interface minima embarcada no firmware; nao exige arquivos externos no ESP32.
  return F("<!doctype html><html><head><meta charset=\"utf-8\">"
           "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
           "<title>Sous Vide</title><style>"
           "body{font-family:Arial;margin:24px;background:#111;color:#eee}"
           ".card{max-width:420px;margin:auto;padding:20px;background:#222;border-radius:12px}"
           "input,button{font-size:18px;padding:10px;margin:5px 0;width:100%;box-sizing:border-box}"
           "button{cursor:pointer}#status{font-size:20px}</style></head><body>"
           "<div class=\"card\"><h1>Termocirculador</h1>"
           "<div id=\"status\">Carregando...</div>"
           "<label>Temperatura (C)</label><input id=\"temp\" type=\"number\" min=\"40\" max=\"80\" value=\"60\">"
           "<label>Duracao (minutos)</label><input id=\"minutes\" type=\"number\" min=\"1\" max=\"4320\" value=\"60\">"
           "<button onclick=\"startCycle()\">Iniciar</button>"
           "<button onclick=\"stopCycle()\">Parar</button>"
           "<hr><h2>Wi-Fi</h2><label>Rede</label><input id=\"ssid\">"
           "<label>Senha</label><input id=\"wifiPassword\" type=\"password\">"
           "<button onclick=\"saveWifi()\">Salvar e reiniciar</button></div>"
           "<script>"
           "async function refresh(){const r=await fetch('/api/status');"
           "const s=await r.json();document.querySelector('#status').innerHTML="
           "`Estado: ${s.running?'Ativo':'Parado'}<br>`+"
           "`Alvo: ${s.setpoint.toFixed(1)} C | Restante: ${Math.floor(s.remaining/60)} min`+"
           "`<hr>`+s.sensors.map(x=>`Sensor ${x.index+1}${x.index===4?' (resistencia)':''}: `+"
           "`${x.temperature===null?'sem leitura':x.temperature.toFixed(1)+' C'}`).join('<br>');"
           "}"
           "async function startCycle(){const t=temp.value*1,m=minutes.value*1;"
           "await fetch(`/api/start?t=${t}&m=${m}`,{method:'POST'});refresh();}"
           "async function stopCycle(){await fetch('/api/stop',{method:'POST'});refresh();}"
           "async function saveWifi(){const ssid=document.querySelector('#ssid').value;"
           "const password=document.querySelector('#wifiPassword').value;"
           "await fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
           "body:`ssid=${encodeURIComponent(ssid)}&password=${encodeURIComponent(password)}`});"
           "alert('Credenciais salvas. Reiniciando...');}"
           "refresh();setInterval(refresh,2000);</script></body></html>");
}

String buildStatusJson() {
  // Compartilha o mesmo formato entre a API web, Bluetooth e monitor serial.
  String json;
  json.reserve(512);
  json = "{";
  json += "\"running\":" + String(state.running ? "true" : "false");
  json += ",\"emergencyStop\":" + String(state.emergencyStop ? "true" : "false");
  json += ",\"heater\":" + String(state.heaterEnabled ? "true" : "false");
  json += ",\"temperature\":" + String(state.heaterTemperatureC, 2);
  json += ",\"setpoint\":" + String(state.setpointC, 2);
  json += ",\"remaining\":" + String(state.remainingSeconds);
  json += ",\"sensorsHealthy\":" + String(state.sensorsHealthy ? "true" : "false");
  json += ",\"sensors\":[";

  for (uint8_t i = 0; i < sensorCount; i++) {
    if (i > 0) {
      json += ",";
    }

    json += "{\"index\":" + String(i);
    json += ",\"address\":\"";
    if (sensorAddressValid[i]) {
      for (uint8_t byteIndex = 0; byteIndex < 8; byteIndex++) {
        if (sensorAddresses[i][byteIndex] < 16) {
          json += "0";
        }
        json += String(sensorAddresses[i][byteIndex], HEX);
      }
    }
    json += "\",\"temperature\":";
    json += sensorTemperatureValid[i]
                ? String(sensorTemperatures[i], 2)
                : String("null");
    json += "}";
  }
  json += "]";
  json += "}";
  return json;
}

void sendJsonStatus() {
  server.send(200, "application/json", buildStatusJson());
}

void configureWebServer() {
  // Rotas locais: interface, estado, controle do ciclo e configuracao de rede.
  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html", htmlPage());
  });
  server.on("/api/status", HTTP_GET, sendJsonStatus);
  server.on("/api/start", HTTP_POST, []() {
    if (!server.hasArg("t") || !server.hasArg("m")) {
      server.send(400, "application/json", "{\"error\":\"Parametros ausentes\"}");
      return;
    }

    const float setpoint = server.arg("t").toFloat();
    const long requestedMinutes = server.arg("m").toInt();
    if (requestedMinutes < 1) {
      server.send(400, "application/json", "{\"error\":\"Parametros invalidos\"}");
      return;
    }

    const uint64_t requestedSeconds = (uint64_t)requestedMinutes * 60ULL;
    if (!startSystem(setpoint, requestedSeconds)) {
      server.send(400, "application/json", "{\"error\":\"Parametros invalidos\"}");
      return;
    }
    sendJsonStatus();
  });
  server.on("/api/stop", HTTP_POST, []() {
    stopSystem("comando web");
    sendJsonStatus();
  });
  server.on("/api/reset", HTTP_POST, []() {
    // Reset manual exige sensores validos para impedir reativacao apos uma falha.
    if (state.sensorsHealthy) {
      state.emergencyStop = false;
      server.send(200, "application/json", "{\"ok\":true}");
    } else {
      server.send(409, "application/json",
                  "{\"error\":\"Sensores nao validados\"}");
    }
  });
  server.on("/api/wifi", HTTP_POST, []() {
    if (!server.hasArg("ssid") || server.arg("ssid").length() == 0) {
      server.send(400, "application/json", "{\"error\":\"Rede ausente\"}");
      return;
    }

    preferences.begin("sous-vide", false);
    preferences.putString("ssid", server.arg("ssid"));
    preferences.putString("password", server.hasArg("password") ? server.arg("password") : "");
    preferences.end();

    server.send(200, "application/json", "{\"ok\":true}");
    delay(100);
    ESP.restart();
  });
  server.onNotFound([]() {
    server.send(404, "application/json", "{\"error\":\"Nao encontrado\"}");
  });
  server.begin();
}

void startWiFi() {
  // Tenta usar as credenciais armazenadas em STA.
  // Se nao houver rede configurada ou a conexao falhar, cria um ponto de acesso local.
  preferences.begin("sous-vide", true);
  String ssid = preferences.getString("ssid", "");
  String password = preferences.getString("password", "");
  preferences.end();

  if (ssid.length() > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), password.c_str());

    uint32_t started = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - started < 10000) {
      delay(100);
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("WiFi conectado: ");
    Serial.println(WiFi.localIP());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("Sous-Vide-Setup", "sousvide");
    Serial.print("Modo configuracao AP: ");
    Serial.println(WiFi.softAPIP());
  }
}

void setup() {
  // Inicializacao unica executada ao energizar ou reiniciar o ESP32.
  Serial.begin(115200);
  pinMode(OPTOCOUPLER_PIN, OUTPUT);
  setHeater(false);

  sensors.begin();
  sensors.setResolution(12);

  const uint8_t count = sensors.getDeviceCount();
  Serial.printf("Sensores DS18B20 encontrados: %u\n", count);
  if (count == 0) {
    state.sensorsHealthy = false;
  }

  if (!SerialBT.begin(BT_DEVICE_NAME)) {
    Serial.println("Falha ao iniciar Bluetooth");
  }

  startWiFi();
  configureWebServer();

  requestTemperatures();
  state.lastSensorMs = millis();
}

void loop() {
  // Agendadores das tarefas periodicas, sem bloquear o loop principal.
  static uint32_t nextSensorRequestMs = 0;
  static uint32_t nextSensorReadMs = 0;
  static uint32_t nextStatusMs = 0;
  static uint32_t nextBluetoothMs = 0;

  const uint32_t now = millis();

  // Recebe e processa comandos de controle enviados por Bluetooth.
  if (now - nextBluetoothMs >= BT_READ_INTERVAL_MS) {
    nextBluetoothMs = now;
    readBluetooth();
  }

  // Solicita uma conversao e, depois, le as temperaturas dos sensores.
  if (now >= nextSensorRequestMs) {
    requestTemperatures();
    nextSensorRequestMs = now + SENSOR_INTERVAL_MS;
    nextSensorReadMs = now + 800;
  }

  if (now >= nextSensorReadMs) {
    nextSensorReadMs = now + SENSOR_INTERVAL_MS;
    readTemperatures();
  }

  // Desliga o aquecedor e trava o sistema se as leituras dos sensores expirarem.
  if (now - state.lastSensorMs > SENSOR_TIMEOUT_MS) {
    state.sensorsHealthy = false;
    state.emergencyStop = true;
    stopSystem("timeout de sensores");
  }

  // Atualiza o tempo restante e encerra o ciclo quando sua duracao termina.
  updateTimer();

  // Atende requisicoes da interface e da API HTTP.
  server.handleClient();

  // Publica periodicamente o estado no monitor serial e no Bluetooth conectado.
  if (now >= nextStatusMs) {
    nextStatusMs = now + STATUS_INTERVAL_MS;
    const String status = buildStatusJson();
    Serial.println(status);
    if (SerialBT.hasClient()) {
      SerialBT.println(status);
    }
  }

  // Cede tempo ao sistema operacional do ESP32 antes de repetir o ciclo.
  delay(2);
}
