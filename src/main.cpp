/*********
  ESP32 Animatronic Control System — "thechild"

  Simplified sibling of the duckling project. Hardware is just:
    - ESP32 (Wi-Fi AP + async HTTP server)
    - Pololu Maestro servo controller (UART)

  No LEDs, no audio. The web UI lets you trigger named emotes that map to
  Maestro script numbers, and an idle mode that fires emotes at random
  intervals using a shuffle-bag order.
*********/

#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <esp_system.h>  // esp_random() — hardware RNG for randomSeed()

// *** IMPORTANT: Customize these values for your installation ***
String droidname = "Grogu";              // Change this! Will be your WiFi SSID
String droidcolor = "green";             // Button color (CSS color name)

// Access Point credentials. SSID uses droidname above.
// *** SECURITY: Change this password before deploying! ***
// Password must be 8-63 characters.
const char* ap_password = "changeme";

// Debug Configuration
#define DEBUG_MODE false  // Set to true to enable verbose serial debugging

// Maestro Servo Controller
#define MAESTRO_ENABLED true      // Set to false if Maestro not connected
#define MAESTRO_SERIAL_NUM 1      // Use Serial1
#define MAESTRO_RX_PIN 16         // ESP32 RX (connects to Maestro TX)
#define MAESTRO_TX_PIN 17         // ESP32 TX (connects to Maestro RX)
#define MAESTRO_BAUD 9600

#include <PololuMaestro.h>
HardwareSerial maestroSerial(MAESTRO_SERIAL_NUM);
MiniMaestro maestro(maestroSerial);
bool maestroAvailable = MAESTRO_ENABLED;

// Action queue: AsyncWebServer handlers enqueue requested paths; loop()
// drains the queue and runs the actual dispatch. Keeps every hardware
// operation (Maestro UART) single-threaded inside loop() so there is no
// concurrent access between the async task and the main task.
#define ACTION_PATH_MAX 32
#define ACTION_QUEUE_DEPTH 8
struct ActionMsg { char path[ACTION_PATH_MAX]; };
QueueHandle_t actionQueue = NULL;

// Idle mode timing
#define IDLE_MIN_DELAY_MS 6000   // Minimum ms from emote trigger to next emote
#define IDLE_MAX_DELAY_MS 15000  // Maximum ms from emote trigger to next emote

// Forward declarations
void shuffleIdleOrder();
void buildStatusJson(String &out);
void pushStatus();
void buildPageHtml(String &out);
void dispatchMaestroAction(const char* path);
void setupWebServer();

// Button definition structure
struct Button {
  const char* path;        // URL path (e.g., "cookie")
  const char* label;       // Button label / status text
  const char* emoji;       // Emoji glyph for the button
  int scriptNumber;        // Maestro script number
};

// EMOTES: Trigger Maestro servo sequences. Ordered to match Maestro script
// programming (0..7).
const Button emotes[] = {
  // path     label    emoji   script#
  {"cookie",  "cookie", "🍪",  0},
  {"force",   "force",  "✨",  1},
  {"lazy",    "lazy",   "🦥",  2},
  {"left",    "left",   "⬅️",  3},
  {"no",      "no",     "👎",  4},
  {"right",   "right",  "➡️",  5},
  {"up",      "up",     "⬆️",  6},
  {"yes",     "yes",    "👍",  7}
};
const int numEmotes = sizeof(emotes) / sizeof(emotes[0]);

// Async HTTP server + SSE event stream for live status pushes
AsyncWebServer server(80);
AsyncEventSource events("/events");

// Page HTML, built once in setup(), reused for every "/" request
String pageHtml;

// Status tracking for web display
String lastEmote = "None";
String systemStatus = "Initializing...";

// Animation/idle state
bool animationRunning = false;
unsigned long lastScriptStatusCheck = 0;
#define SCRIPT_STATUS_POLL_MS 150  // How often to poll Maestro for script completion

bool idleMode = false;
bool idleSequenceRunning = false;
unsigned long idleNextEmoteTime = 0;
int idleShuffleOrder[16];  // Max emote count
int idleShuffleIndex = 0;

void setup() {
  Serial.begin(115200);

  // Action queue (async handlers -> loop()) — sized for 8 buffered clicks.
  actionQueue = xQueueCreate(ACTION_QUEUE_DEPTH, sizeof(ActionMsg));

  // Initialize Maestro Serial Connection
  if (maestroAvailable) {
    maestroSerial.begin(MAESTRO_BAUD, SERIAL_8N1, MAESTRO_RX_PIN, MAESTRO_TX_PIN);
    // Short read timeout so getErrors()/getScriptStatus() can't stall loop()
    // for a full second if the Maestro isn't replying on RX.
    maestroSerial.setTimeout(80);
    Serial.println("Maestro serial initialized");
  } else {
    Serial.println("Maestro disabled in configuration");
  }

  // Seed the RNG from the ESP32's hardware RNG so the idle-emote shuffle
  // actually differs across power-cycles.
  randomSeed(esp_random());

  // Configure Access Point
  Serial.println("Configuring Access Point...");

  IPAddress local_IP(192, 168, 4, 1);
  IPAddress gateway(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);
  WiFi.softAPConfig(local_IP, gateway, subnet);
  WiFi.softAP(droidname.c_str(), ap_password);

  Serial.println("");
  Serial.println("Access Point started!");
  Serial.print("SSID: ");
  Serial.println(droidname);
  Serial.print("Password: ");
  Serial.println(ap_password);
  Serial.print("AP IP address: ");
  Serial.println(WiFi.softAPIP());
  Serial.println("Connect to this network and navigate to http://192.168.4.1");

  systemStatus = "Ready";

  // Build the page HTML once (uses droidname/droidcolor, never changes)
  buildPageHtml(pageHtml);

  setupWebServer();
}

// Builds the system-state JSON into out. Used by SSE pushes.
void buildStatusJson(String &out) {
  out = "{\"lastEmote\":\"";
  out += lastEmote;
  out += "\",\"idle\":";
  out += (idleMode ? "true" : "false");
  out += ",\"maestro\":";
  out += (maestroAvailable ? "true" : "false");
  out += ",\"status\":\"";
  out += systemStatus;
  out += "\"}";
}

// Pushes current state to all SSE subscribers. Cheap if no clients connected.
void pushStatus() {
  if (events.count() == 0) return;
  String json;
  buildStatusJson(json);
  events.send(json.c_str(), "message", millis());
}

// Helper function to trigger an emote
void triggerButton(const Button &button, bool fromIdle = false) {
  // Any user-initiated trigger cancels idle mode
  if (!fromIdle) {
    idleMode = false;
    idleSequenceRunning = false;
  }

  lastEmote = button.label;

  #if DEBUG_MODE
    Serial.print("Triggering: ");
    Serial.println(button.path);
  #endif

  if (button.scriptNumber >= 0) {
    if (maestroAvailable) {
      #if DEBUG_MODE
        Serial.print("Activating maestro sequence ");
        Serial.println(button.scriptNumber);
      #endif
      maestro.restartScript(button.scriptNumber);
      animationRunning = true;
      #if DEBUG_MODE
        // Read back Maestro errors + script status to confirm the chip is
        // listening. getErrors() also clears the error register. A nonzero
        // errors value means the command reached the Maestro but was
        // rejected (often: no script at that slot, or serial mode wrong).
        delay(5);  // give the Maestro a moment to process before we query
        uint16_t merr = maestro.getErrors();
        uint8_t mstat = maestro.getScriptStatus();
        Serial.print("Maestro errors=0x");
        Serial.print(merr, HEX);
        Serial.print(" scriptStatus=");
        Serial.println(mstat);
      #endif
    } else {
      Serial.println("Maestro script requested but Maestro not available");
    }
  }
}

// Append one button's HTML to out. Click fires JS that hits /maestro/<path>.
// data-path lets JS toggle the .on highlight on the right button.
void appendButton(String &out, const Button &button) {
  out += "<button data-path=\"";
  out += button.path;
  out += "\" onclick=\"t('";
  out += button.path;
  out += "')\" class=\"button emote\">";
  out += "<span class=\"emoji\">";
  out += button.emoji;
  out += "</span><span class=\"elabel\">";
  out += button.label;
  out += "</span></button>";
}

// Builds the full control page HTML into out. Called once at startup; the
// result is stored in pageHtml and served by the "/" route handler.
void buildPageHtml(String &out) {
  out.reserve(3072);
  out = "<!DOCTYPE html><html>"
        "<head><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
        "<link rel=\"icon\" href=\"data:,\">"
        "<style>"
        "* { margin: 0; padding: 0; box-sizing: border-box; }"
        "html { font-family: Helvetica, Arial, sans-serif; }"
        "body { background-color: #1a1a1a; color: #ffffff; padding: 11px; padding-bottom: 78px; }"
        "h1 { text-align: center; margin-bottom: 15px; font-size: 24px; }"
        "h2 { text-align: center; margin: 15px 0 8px 0; font-size: 17px; color: #aaa; }"
        ".button-grid { display: grid; grid-template-columns: repeat(auto-fit, 88px); gap: 10px;"
        "max-width: 1200px; margin: 0 auto 16px auto; justify-content: center; }"
        ".button { background-color: ";
  out += droidcolor;
  out += "; border: none; border-radius: 50%; aspect-ratio: 1 / 1;"
         "color: white; padding: 6px; font-family: inherit; font-size: 12px; font-weight: bold;"
         "cursor: pointer; transition: all 0.3s; text-align: center; box-shadow: 0 3px 5px rgba(0,0,0,0.3);"
         "display: flex; align-items: center; justify-content: center; }"
         ".button:hover { transform: translateY(-2px); box-shadow: 0 5px 9px rgba(0,0,0,0.4); opacity: 0.9; }"
         ".button:active { transform: translateY(0); box-shadow: 0 2px 3px rgba(0,0,0,0.3); }"
         ".button.on { outline: 3px solid #ffffff; outline-offset: -3px; filter: brightness(1.25); }"
         ".button.emote { flex-direction: column; gap: 3px; padding: 6px 4px; }"
         ".button.emote .emoji { font-size: 28px; line-height: 1; }"
         ".button.emote .elabel { font-size: 10px; font-weight: normal; opacity: 0.85; }"
         ".toggle-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(180px, 1fr)); gap: 8px; max-width: 1200px; margin: 0 auto 15px auto; }"
         ".toggle { background-color: #2a2a2a; border: 1px solid #444; border-radius: 6px; padding: 12px 16px;"
         "cursor: pointer; display: flex; align-items: center; justify-content: space-between; gap: 12px;"
         "font-size: 15px; font-weight: bold; color: white; transition: all 0.2s;"
         "box-shadow: 0 3px 5px rgba(0,0,0,0.3); user-select: none; -webkit-tap-highlight-color: transparent; }"
         ".toggle:hover { background-color: #353535; transform: translateY(-2px); box-shadow: 0 5px 9px rgba(0,0,0,0.4); }"
         ".toggle:active { transform: translateY(0); }"
         ".toggle-switch { width: 42px; height: 24px; background: #555; border-radius: 12px;"
         "position: relative; flex-shrink: 0; transition: background 0.2s; }"
         ".toggle-switch::before { content: ''; position: absolute; top: 3px; left: 3px;"
         "width: 18px; height: 18px; background: white; border-radius: 50%; transition: transform 0.2s; }"
         ".toggle.on { background-color: #1f3a2a; border-color: #4ade80; }"
         ".toggle.on .toggle-switch { background: #4ade80; }"
         ".toggle.on .toggle-switch::before { transform: translateX(18px); }"
         ".status-console { position: fixed; bottom: 0; left: 0; right: 0; background-color: #2a2a2a;"
         "border-top: 2px solid #444; padding: 8px 11px; box-shadow: 0 -2px 8px rgba(0,0,0,0.5); }"
         ".status-console h3 { margin: 0 0 6px 0; font-size: 11px; color: #888; text-align: center; }"
         ".status-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(112px, 1fr)); gap: 6px;"
         "max-width: 1200px; margin: 0 auto; font-size: 9px; }"
         ".status-item { background-color: #1a1a1a; padding: 5px 8px; border-radius: 3px; border: 1px solid #444; }"
         ".status-item strong { color: #aaa; margin-right: 5px; }"
         "</style></head>"
         "<body><h1>Animatronic Control System (";
  out += droidname;
  out += ")</h1>";

  out += "<h2>Emotes</h2><div class=\"button-grid\">";
  for (int i = 0; i < numEmotes; i++) appendButton(out, emotes[i]);
  out += "</div>";

  out += "<h2>Toggles</h2><div class=\"toggle-grid\">"
         "<div class=\"toggle\" id=\"tog-idle\" onclick=\"tidle()\">"
           "<span>Idle Mode</span><span class=\"toggle-switch\"></span>"
         "</div>"
         "</div>";

  // Status console: static structure, values populated by SSE pushes
  out += "<div class=\"status-console\"><h3>System Status</h3><div class=\"status-grid\">"
         "<div class=\"status-item\"><strong>Network:</strong> ";
  out += droidname;
  out += " (192.168.4.1)</div>"
         "<div class=\"status-item\"><strong>Maestro:</strong> <span id=\"ms\">&mdash;</span></div>"
         "<div class=\"status-item\"><strong>Idle:</strong> <span id=\"im\">&mdash;</span></div>"
         "<div class=\"status-item\"><strong>Status:</strong> <span id=\"ss\">&mdash;</span></div>"
         "<div class=\"status-item\"><strong>Last:</strong> <span id=\"le\">&mdash;</span></div>"
         "</div></div>";

  // Embedded JS: fire-and-forget action triggers + SSE for live status pushes.
  out += "<script>"
         "let st={};"
         "function r(d){if(!d)return;st=d;"
         "document.getElementById('le').textContent=d.lastEmote;"
         "document.getElementById('im').textContent=d.idle?'On':'Off';"
         "document.getElementById('ms').textContent=d.maestro?'Connected':'Disabled';"
         "document.getElementById('ss').textContent=d.status;"
         "document.getElementById('tog-idle').classList.toggle('on',!!d.idle);}"
         "async function t(p){try{await fetch('/maestro/'+p);}catch(e){}}"
         "function tidle(){t(st.idle?'idle_stop':'idle_start');}"
         "const es=new EventSource('/events');"
         "es.onmessage=e=>{try{r(JSON.parse(e.data));}catch(err){}};"
         "</script>"
         "</body></html>";
}

void shuffleIdleOrder() {
  for (int i = 0; i < numEmotes; i++) {
    idleShuffleOrder[i] = i;
  }
  for (int i = numEmotes - 1; i > 0; i--) {
    int j = random(0, i + 1);
    int tmp = idleShuffleOrder[i];
    idleShuffleOrder[i] = idleShuffleOrder[j];
    idleShuffleOrder[j] = tmp;
  }
}

// Runs the action identified by the path component after "/maestro/".
void dispatchMaestroAction(const char* path) {
  bool handled = false;
  if (strcmp(path, "idle_start") == 0) {
    shuffleIdleOrder();
    idleShuffleIndex = 0;
    idleSequenceRunning = false;
    idleNextEmoteTime = millis() + random(IDLE_MIN_DELAY_MS, IDLE_MAX_DELAY_MS);
    idleMode = true;
    lastEmote = "idle mode on";
    #if DEBUG_MODE
      Serial.println("Idle mode started");
    #endif
    handled = true;
  } else if (strcmp(path, "idle_stop") == 0) {
    idleMode = false;
    idleSequenceRunning = false;
    lastEmote = "idle mode off";
    #if DEBUG_MODE
      Serial.println("Idle mode stopped");
    #endif
    handled = true;
  }
  if (!handled) {
    for (int i = 0; i < numEmotes && !handled; i++) {
      if (strcmp(path, emotes[i].path) == 0) {
        triggerButton(emotes[i]);
        handled = true;
      }
    }
  }
  if (handled) pushStatus();
}

void setupWebServer() {
  // Main page (built once at startup, just streamed out here)
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    req->send(200, "text/html; charset=utf-8", pageHtml);
  });

  // Server-Sent Events endpoint — clients open once, receive pushes.
  events.onConnect([](AsyncEventSourceClient *client) {
    String json;
    buildStatusJson(json);
    client->send(json.c_str(), "message", millis());
  });
  server.addHandler(&events);

  // Dynamic /maestro/<path> dispatcher. Handled via onNotFound to avoid
  // depending on the ASYNCWEBSERVER_REGEX build flag. The path is enqueued
  // for loop() to actually execute; this keeps all hardware operations on a
  // single thread (no Serial1 concurrency with the async task).
  server.onNotFound([](AsyncWebServerRequest *req) {
    const String &url = req->url();
    if (req->method() == HTTP_GET && url.startsWith("/maestro/")) {
      if (actionQueue) {
        ActionMsg msg;
        strncpy(msg.path, url.c_str() + 9, ACTION_PATH_MAX - 1);
        msg.path[ACTION_PATH_MAX - 1] = '\0';
        xQueueSend(actionQueue, &msg, 0);  // non-blocking; drop if full
      }
      req->send(200, "text/plain", "OK");
    } else {
      req->send(404, "text/plain", "Not Found");
    }
  });

  server.begin();
}

void loop(){
  // Drain any actions queued by the async HTTP task.
  if (actionQueue) {
    ActionMsg msg;
    while (xQueueReceive(actionQueue, &msg, 0) == pdTRUE) {
      dispatchMaestroAction(msg.path);
    }
  }

  // Rate-limited Maestro poll cycle: detect animation end and advance idle
  // mode to the next-emote scheduler. All hardware ops stay single-threaded
  // inside loop() — no concurrent access with the async network task.
  if (animationRunning && maestroAvailable &&
      (millis() - lastScriptStatusCheck >= SCRIPT_STATUS_POLL_MS)) {
    lastScriptStatusCheck = millis();

    if (maestro.getScriptStatus() == 1) {  // 1 = script stopped
      animationRunning = false;

      if (idleMode) {
        idleSequenceRunning = false;
        idleNextEmoteTime = millis() + random(IDLE_MIN_DELAY_MS, IDLE_MAX_DELAY_MS);
      }

      pushStatus();
    }
  }

  // Fire the next idle emote when the timer expires and no sequence is running
  if (idleMode && !idleSequenceRunning && millis() >= idleNextEmoteTime) {
    int idx = idleShuffleOrder[idleShuffleIndex];
    triggerButton(emotes[idx], true);
    idleSequenceRunning = true;
    idleShuffleIndex++;
    if (idleShuffleIndex >= numEmotes) {
      shuffleIdleOrder();
      idleShuffleIndex = 0;
    }
    // If Maestro is unavailable, we won't get the normal script-end callback —
    // schedule the next emote from here instead.
    if (!maestroAvailable) {
      idleSequenceRunning = false;
      idleNextEmoteTime = millis() + random(IDLE_MIN_DELAY_MS, IDLE_MAX_DELAY_MS);
    }
    pushStatus();
  }

  // HTTP handling lives in AsyncWebServer's own task; loop() just runs droid state.
  // A small delay keeps the watchdog happy and yields to the WiFi/HTTP tasks.
  delay(2);
}
