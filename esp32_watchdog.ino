#include <WiFi.h>
#include <ESP32Ping.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>

// DEBUG: set to 1 to skip actual Ping.ping() calls (quick test to confirm blocking)
#define SKIP_PINGS_FOR_DEBUG 0

// --- CONFIG: ajuste conforme necessário ---
const char* WIFI_SSID = "";
const char* WIFI_PASS = "";

const char* HOST_GOOGLE = "8.8.8.8";
const char* HOST_CLOUDFLARE = "1.1.1.1";
const char* HOST_OPENDNS = "208.67.222.222";

const uint8_t RELAY_PIN = 2;            // GPIO do rele
// reduzi para debugging (ajuste depois)
const uint8_t PING_ATTEMPTS = 1;        // quantas tentativas por host (teste)
const uint16_t PING_TIMEOUT_MS = 1000;   // timeout por ping (ms)

const unsigned long CHECK_INTERVAL_MS = 5000UL; // checagem completa a cada 5s (teste)
const unsigned long RELAY_ON_MS = 5000UL;        // tempo ligado do relé (5s)
const unsigned long RESET_DELAY_MS = 300000UL;   // tempo de bloqueio após reset (300s)
// Tempo mínimo após boot do ESP antes de permitir reset do roteador (aguarda boot do roteador)
const unsigned long BOOT_DELAY_MS = 300000UL;    // 5 minutos (300s)
// Número de verificações consecutivas onde TODOS os 3 hosts devem falhar
const uint8_t REQUIRED_CONSECUTIVE_FAILS = 5;
// Após esse número de ciclos de reset do roteador sem restauração, reiniciar o ESP
const uint8_t MAX_ROUTER_RESET_ATTEMPTS = 3;
// Botão físico para desconectar WiFi enquanto estiver pressionado
// NÃO use GPIO1 (TX0) pois interfere com Serial; escolha um pino disponível no ESP32-C3
// Usando por padrão GPIO4 (comum em devkits C3)
const uint8_t BUTTON_PIN = 4;                // GPIO usado para o botão (ativo LOW)
const unsigned long BUTTON_DEBOUNCE_MS = 50;  // debounce (ms)
// -------------------------------------------

// estados
bool failed_google = false;
bool failed_cloudflare = false;
bool failed_opendns = false;

bool resetando = false;
unsigned long reset_start_ms = 0;

bool relay_active = false;
unsigned long relay_start_ms = 0;

// contador de checagens consecutivas em que TODOS os 3 hosts falharam
uint8_t consecutive_all_failures = 0;

// botão / controle manual de WiFi
bool manual_wifi_disabled = false;
int last_button_state = HIGH;
unsigned long last_button_change_ms = 0;

// contador de quantas vezes o código já resetou (cortou) o roteador consecutivamente
uint8_t router_reset_attempts = 0;

// timestamp do boot do ESP (para aguardar boot do roteador)
unsigned long boot_time_ms = 0;

unsigned long last_check_ms = 0;
unsigned long last_loop_print_ms = 0;

void printNetworkInfo() {
  IPAddress ip = WiFi.localIP();
  IPAddress mask = WiFi.subnetMask();
  IPAddress gw = WiFi.gatewayIP();
  IPAddress dns1 = WiFi.dnsIP(0);
  IPAddress dns2 = WiFi.dnsIP(1);

  Serial.println("Informações de rede:");
  Serial.print("  IP:       "); Serial.println(ip);
  Serial.print("  Máscara:  "); Serial.println(mask);
  Serial.print("  Gateway:  "); Serial.println(gw);
  Serial.print("  DNS1:     "); Serial.println(dns1);
  Serial.print("  DNS2:     "); Serial.println(dns2);
}

void setup() {
  Serial.begin(115200);
  delay(100);

  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW); // rele desligado por padrão

  // botão: entrada com pullup interno (botão conecta ao GND quando pressionado)
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  last_button_state = digitalRead(BUTTON_PIN);
  last_button_change_ms = millis();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("Conectando no WiFi '%s' ...\n", WIFI_SSID);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(200);
    Serial.print('.');
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi conectado, IP: ");
    Serial.println(WiFi.localIP());
    printNetworkInfo();
    // evita execução imediata das checagens assim que o setup terminar
    last_check_ms = millis();
  } else {
    Serial.println("\nFalha na conexão WiFi (continuando, pings irão falhar até o WiFi estar disponível).");
  }
  
  // registra momento do boot para aguardar inicialização do roteador
  boot_time_ms = millis();
  Serial.printf("Boot concluído. Ações no relé bloqueadas por %lu segundos (tempo de boot do roteador).\n", BOOT_DELAY_MS / 1000);
}

// Faz uma tentativa TCP não-bloqueante de conectar em `host:port` com timeout em ms.
// Retorna true se a conexão foi estabelecida antes do timeout.
bool tcpConnectCheck(const char* host, uint16_t port, uint32_t timeout_ms) {
  struct addrinfo hints;
  struct addrinfo *res = NULL;
  char portstr[8];
  snprintf(portstr, sizeof(portstr), "%u", port);
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET; // IPv4 apenas (os hosts são IPs IPv4 neste projeto)
  hints.ai_socktype = SOCK_STREAM;

  int err = getaddrinfo(host, portstr, &hints, &res);
  if (err != 0 || res == NULL) {
    if (res) freeaddrinfo(res);
    return false;
  }

  int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (sock < 0) {
    freeaddrinfo(res);
    return false;
  }

  // set non-blocking
  int flags = fcntl(sock, F_GETFL, 0);
  fcntl(sock, F_SETFL, flags | O_NONBLOCK);

  int rc = connect(sock, res->ai_addr, res->ai_addrlen);
  if (rc == 0) {
    // conectado imediatamente
    close(sock);
    freeaddrinfo(res);
    return true;
  }

  if (errno != EINPROGRESS) {
    close(sock);
    freeaddrinfo(res);
    return false;
  }

  // aguardar com select
  fd_set wfds;
  FD_ZERO(&wfds);
  FD_SET(sock, &wfds);
  struct timeval tv;
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;

  int sel = select(sock + 1, NULL, &wfds, NULL, &tv);
  if (sel > 0 && FD_ISSET(sock, &wfds)) {
    int so_error = 0;
    socklen_t len = sizeof(so_error);
    getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &len);
    if (so_error == 0) {
      close(sock);
      freeaddrinfo(res);
      return true;
    }
  }

  close(sock);
  freeaddrinfo(res);
  return false;
}

// wrapper que substitui ICMP ping por uma verificação TCP rápida (porta 53)
bool pingHost(const char* host) {
  for (uint8_t i = 0; i < PING_ATTEMPTS; ++i) {
    unsigned long t0 = millis();
    Serial.printf("   pingHost(tcp): tentativa %u -> %s (início %lu)\n", i+1, host, t0);
    // testar TCP na porta 53 (DNS) — servidores públicos costumam aceitar TCP
    bool ok = tcpConnectCheck(host, 53, PING_TIMEOUT_MS);
    unsigned long dt = millis() - t0;
    Serial.printf("   pingHost(tcp): tentativa %u -> %s (duração %lu ms) resultado=%s\n", i+1, host, dt, ok ? "OK" : "FALHA");
    if (ok) return true;
    delay(50);
  }
  return false;
}

void triggerRelayCycle() {
  if (relay_active) return; // já ativo
  Serial.println("Acionando ciclo do relé."); 
  digitalWrite(RELAY_PIN, HIGH);
  relay_active = true;
  relay_start_ms = millis();

  resetando = true;
  reset_start_ms = millis();
  // contar tentativa de reset do roteador
  if (router_reset_attempts < 255) router_reset_attempts++;
  Serial.printf("Tentativas de reset do roteador: %u/%u\n", router_reset_attempts, MAX_ROUTER_RESET_ATTEMPTS);
}

// loop não-bloqueante
void loop() {
  unsigned long now = millis();
  // imprime o tick com baixa frequência para evitar spam no serial
  if (now - last_loop_print_ms >= 500) {
    last_loop_print_ms = now;
    //Serial.printf("loop tick: %lu ms\n", now);
  }

  // ---------- leitura do botão (debounce, borda) ----------
  int btn = digitalRead(BUTTON_PIN);
  if (btn != last_button_state) {
    if (now - last_button_change_ms >= BUTTON_DEBOUNCE_MS) {
      // mudança estável
      last_button_change_ms = now;
      last_button_state = btn;
      if (btn == LOW) {
        // botão pressionado -> desconectar WiFi
        if (!manual_wifi_disabled) {
          Serial.println("Botão pressionado -> desabilitando WiFi (desconexão manual).");
          WiFi.disconnect(true);
          WiFi.mode(WIFI_OFF);
          manual_wifi_disabled = true;
        }
      } else {
        // botão liberado -> reconectar WiFi
        if (manual_wifi_disabled) {
          Serial.println("Botão liberado -> reativando WiFi e reconectando.");
          WiFi.mode(WIFI_STA);
          WiFi.begin(WIFI_SSID, WIFI_PASS);
          // resetar contadores e forçar nova checagem futura
          consecutive_all_failures = 0;
          failed_google = failed_cloudflare = failed_opendns = false;
          last_check_ms = now;
          // tentar aguardar brevemente pela conexão para imprimir informações de rede
          unsigned long tstart = millis();
          while (millis() - tstart < 3000) {
            if (WiFi.status() == WL_CONNECTED) {
              Serial.println("Reconectado ao WiFi:");
              printNetworkInfo();
              router_reset_attempts = 0; // limpar tentativas ao reconectar
              break;
            }
            delay(100);
          }
          manual_wifi_disabled = false;
        }
      }
    }
  }
  // ----------------------------------------------------------

  // 1) parada do relé (se ativo e tempo estourou)
  if (relay_active && (now - relay_start_ms >= RELAY_ON_MS)) {
    digitalWrite(RELAY_PIN, LOW);
    relay_active = false;
    Serial.println("Relé desligado.");
  }

  // 2) limpar resetando se o tempo expirou (assíncrono)
  if (resetando && (now - reset_start_ms >= RESET_DELAY_MS)) {
    resetando = false;
    Serial.println("Janela de reset expirada; pronto para próximo ciclo.");
    // Se já atingimos o número máximo de resets do roteador e a conexão continua down,
    // reiniciamos o ESP para tentar recuperar
    if (router_reset_attempts >= MAX_ROUTER_RESET_ATTEMPTS) {
      // ainda não conectado?
      if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("Tentativas de reset do roteador (%u) excedidas e WiFi ainda indisponível -> reiniciando ESP.\n", router_reset_attempts);
        delay(100);
        ESP.restart();
      } else {
        // caso a conexão tenha voltado durante a janela, limpe o contador
        router_reset_attempts = 0;
      }
    }
  }

  // 3) checagem periódica (rodando sequencialmente)
  if (now - last_check_ms >= CHECK_INTERVAL_MS) {
    last_check_ms = now;

    // Verifica conectividade WiFi antes de pings (opcional)
    Serial.println("Iniciando verificação de conectividade...");
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("WiFi não conectado — pulando pings (serão marcados como falha).");
      // Se quiser marcar como falha sem ping, mantenha flags true; aqui deixamos como failed.
      failed_google = true;
      failed_cloudflare = true;
      failed_opendns = true;
    } else {
    #if SKIP_PINGS_FOR_DEBUG
      Serial.println("Debug: pulando pings reais (SKIP_PINGS_FOR_DEBUG=1).\n   Simulando OK para todos os hosts.");
      {
        bool ok = true;
        failed_google = !ok;
        Serial.printf("   Google -> %s\n", ok ? "OK" : "FALHA");
        failed_cloudflare = !ok;
        Serial.printf("   Cloudflare -> %s\n", ok ? "OK" : "FALHA");
        failed_opendns = !ok;
        Serial.printf("   OpenDNS -> %s\n", ok ? "OK" : "FALHA");
      }
      Serial.println("Verificação de conectividade finalizada (debug skip).");
    #else
      // Google
      Serial.printf("-> Pingando Google (%s) ...\n", HOST_GOOGLE);
      bool ok = pingHost(HOST_GOOGLE);
      failed_google = !ok;
      Serial.printf("   Google -> %s\n", ok ? "OK" : "FALHA");

      // Cloudflare
      Serial.printf("-> Pingando Cloudflare (%s) ...\n", HOST_CLOUDFLARE);
      ok = pingHost(HOST_CLOUDFLARE);
      failed_cloudflare = !ok;
      Serial.printf("   Cloudflare -> %s\n", ok ? "OK" : "FALHA");

      // OpenDNS
      Serial.printf("-> Pingando OpenDNS (%s) ...\n", HOST_OPENDNS);
      ok = pingHost(HOST_OPENDNS);
      failed_opendns = !ok;
      Serial.printf("   OpenDNS -> %s\n", ok ? "OK" : "FALHA");

      Serial.println("Verificação de conectividade finalizada.");
    #endif
    }

    // 4) considerar falha apenas se TODOS os 3 hosts falharem por N checagens consecutivas
    bool all_failed = failed_google && failed_cloudflare && failed_opendns;

    if (all_failed) {
      if (consecutive_all_failures < 255) consecutive_all_failures++;
      Serial.printf("Todos os hosts falharam nesta checagem (%u/%u consecutivas)\n", consecutive_all_failures, REQUIRED_CONSECUTIVE_FAILS);
    } else {
      if (consecutive_all_failures > 0) {
        consecutive_all_failures = 0;
        Serial.println("Ao menos um host OK -> contador de falhas consecutivas zerado.");
        // conexão restabelecida -> zerar contador de tentativas de reset do roteador
        if (router_reset_attempts > 0) {
          router_reset_attempts = 0;
          Serial.println("Tentativas de reset do roteador zeradas devido à restauração da conectividade.");
        }
      }
      Serial.printf("Flags de status: google=%d cloudflare=%d opendns=%d resetando=%d\n",
                    failed_google, failed_cloudflare, failed_opendns, resetando);
    }

    // 5) se atingimos o número requerido de falhas consecutivas e não estamos em janela de reset, acionamos ciclo
    if (consecutive_all_failures >= REQUIRED_CONSECUTIVE_FAILS && !resetando) {
      // verificar se já passou o tempo de boot do roteador
      if (millis() - boot_time_ms < BOOT_DELAY_MS) {
        Serial.printf("Todos os hosts falharam %u vezes consecutivas, mas ainda no período de espera de boot (%lu s restantes).\n", 
                      consecutive_all_failures, (BOOT_DELAY_MS - (millis() - boot_time_ms)) / 1000);
      } else {
        Serial.printf("Todos os hosts falharam %u vezes consecutivas -> acionando relé.\n", consecutive_all_failures);
        triggerRelayCycle();
        consecutive_all_failures = 0; // limpa contador após ação
      }
    }
  }

  // pequenas pausas para evitar loop ocupado; mantemos responsivo
  delay(1);
}