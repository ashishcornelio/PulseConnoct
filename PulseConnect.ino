#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include "MAX30100_PulseOximeter.h"
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ===================== EDIT THESE =====================
const char* WIFI_SSID     = "YOUR_WIFI_NAME";      // router or the old phone's hotspot
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char* SERVER        = "http://192.168.1.10:5000"; // old phone (Termux) LAN IP, NOT localhost
const char* API_TOKEN     = "change-me";           // must match PULSE_TOKEN on the server
const char* DEVICE_ID     = "WB001";

// ---- Motion start (any direction) ----
const float  WAKE_DELTA_G        = 0.15f;  // change on ANY axis (X, Y or Z) vs. the settled reading, in g
const float  WAKE_GYRO_DPS       = 25.0f;  // or rotation faster than this (catches twisting/tilting)
const int    WAKE_CONFIRM_SAMPLES = 3;     // consecutive 20 ms samples needed (filters single-sample noise)
const unsigned long STANDBY_AFTER_MS = 0;  // 0 = once started, stay on. e.g. 300000 = return to standby after 5 min without movement
// ======================================================

#define SDA_PIN 21
#define SCL_PIN 22
#define TOUCH_PIN 32
#define RED_LED 25
#define GREEN_LED 26
#define MOTOR_PIN 27

const unsigned long UPLOAD_MS   = 5000;   // health upload interval
const unsigned long POLL_MS     = 5000;   // fallback poll (server push is the primary path)
const unsigned long REGISTER_MS = 15000;  // heartbeat/registration interval
const float REF_ALPHA = 0.02f;            // how slowly the "settled" reference follows the sensor (~1 s)

Adafruit_SSD1306 oled(128,64,&Wire,-1);
Adafruit_MPU6050 mpu;
PulseOximeter pox;
WebServer ap(80);   // serves the AP page AND receives /connect, /disconnect pushes from the server

bool oledOK=false, mpuOK=false, poxOK=false, uploadEnabled=false;
bool running=false;                       // false = standby, waiting for first movement
bool wasUp=false;
float hr=0, oxygen=0, accG=1, gyroDps=0, baseline=0;
bool baselineReady=false, anomaly=false, moving=false;
float baselineSum=0; int baselineCount=0;

// motion-start tracking
float refX=0, refY=0, refZ=0; bool refSet=false; int hitCount=0;
unsigned long lastMotion=0;

enum FallState { NORMAL=0, FREEFALL=1, IMPACT_CHECK=2, SUSPECTED=3, UNACKNOWLEDGED=4 };
FallState fallState=NORMAL;
unsigned long freeAt=0, impactAt=0, stillAt=0, suspectAt=0;
unsigned long lastMpu=0,lastOled=0,lastUpload=0,lastPoll=0,lastRegister=0,lastBase=0;
bool eventLatched=false;

const char PAGE[] PROGMEM=R"HTML(
<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<style>body{font:16px Arial;background:#101923;color:#eee;padding:20px}section{background:#1d2c3b;padding:16px;border-radius:12px;margin:12px 0}.v{font-size:28px;color:#35d6b5}</style></head>
<body><h2>PulseConnect · Standalone</h2><section>Device WB001 · ESP32 access point</section>
<section>Heart rate <b class="v" id="h">--</b> BPM</section><section>SpO2 <b class="v" id="s">--</b>%</section>
<section>Fall status <b id="f">--</b></section>
<script>async function u(){try{let d=await(await fetch('/status')).json();h.textContent=d.heart_rate.toFixed(0);s.textContent=d.spo2.toFixed(0);f.textContent=d.fall_label}catch(e){}}setInterval(u,1500);u()</script></body></html>)HTML";

String fallText(){
 switch(fallState){case FREEFALL:return "Possible free fall";case IMPACT_CHECK:return "Impact - checking";case SUSPECTED:return "Fall suspected - touch to cancel";case UNACKNOWLEDGED:return "Unacknowledged fall";default:return "Normal";}
}
String payload(){
 StaticJsonDocument<512> d;
 d["device_id"]=DEVICE_ID; d["heart_rate"]=hr; d["spo2"]=oxygen;
 d["baseline_hr"]=baselineReady?baseline:0; d["acceleration_g"]=accG;
 d["gyro_dps"]=gyroDps; d["fall_state"]=(int)fallState;
 d["fall_label"]=fallText(); d["fall_detected"]=(fallState==SUSPECTED||fallState==UNACKNOWLEDGED);
 d["fall_acknowledged"]=!eventLatched; d["anomaly"]=anomaly;
 d["sensor_valid"]=mpuOK&&poxOK; d["uptime_ms"]=millis();
 String out; serializeJson(d,out); return out;
}
void setOutputs(){
 bool warning=(fallState>=SUSPECTED)||anomaly;
 digitalWrite(RED_LED,warning); digitalWrite(GREEN_LED,!warning&&(mpuOK&&poxOK));
 if(fallState==SUSPECTED) digitalWrite(MOTOR_PIN,(millis()/350)%2);
 else if(fallState==UNACKNOWLEDGED) digitalWrite(MOTOR_PIN,HIGH);
 else if(anomaly) digitalWrite(MOTOR_PIN,(millis()/700)%2);
 else digitalWrite(MOTOR_PIN,LOW);
}

// ---------- Standby <-> running ----------
void startRunning(){
 running=true; lastMotion=millis(); wasUp=false;
 Serial.println("Movement detected - starting");
 if(oledOK){oled.dim(false);}
 if(poxOK)pox.resume();
 WiFi.persistent(false);
 WiFi.mode(WIFI_AP_STA);WiFi.softAP("PulseConnect-WB001","pulse1234");
 WiFi.setAutoReconnect(true);   // rejoin automatically if the phone/router drops
 WiFi.setSleep(false);          // Wi-Fi power-save makes incoming server requests slow or lost
 ap.begin();
 if(String(WIFI_SSID)!="YOUR_WIFI_NAME")WiFi.begin(WIFI_SSID,WIFI_PASSWORD);
}
void stopRunning(){
 Serial.println("No movement - returning to standby");
 running=false; uploadEnabled=false; wasUp=false;
 ap.stop();WiFi.disconnect(true);WiFi.softAPdisconnect(true);WiFi.mode(WIFI_OFF);
 digitalWrite(RED_LED,LOW);digitalWrite(GREEN_LED,LOW);digitalWrite(MOTOR_PIN,LOW);
 if(poxOK)pox.shutdown();
 if(oledOK)oled.dim(true);
 hr=0;oxygen=0;refSet=false;hitCount=0;
}

void movement(){
 if(!mpuOK)return;
 sensors_event_t a,g,t; mpu.getEvent(&a,&g,&t);
 float x=a.acceleration.x/9.80665f,y=a.acceleration.y/9.80665f,z=a.acceleration.z/9.80665f;
 accG=sqrtf(x*x+y*y+z*z);
 float gx=g.gyro.x*57.2958f,gy=g.gyro.y*57.2958f,gz=g.gyro.z*57.2958f;
 gyroDps=sqrtf(gx*gx+gy*gy+gz*gz);
 unsigned long n=millis();

 // Direction-independent motion detection: compare each axis with the slowly-updated
 // "settled" reading. Any axis changing (or any rotation) counts, so it does not matter
 // which way the band is moved or tilted. The old |a| test missed tilts that keep |a| = 1 g.
 bool twitch=false;
 if(!refSet){refX=x;refY=y;refZ=z;refSet=true;}
 else{
   float d=fmaxf(fabsf(x-refX),fmaxf(fabsf(y-refY),fabsf(z-refZ)));
   twitch=(d>WAKE_DELTA_G||gyroDps>WAKE_GYRO_DPS);
   refX+=REF_ALPHA*(x-refX);refY+=REF_ALPHA*(y-refY);refZ+=REF_ALPHA*(z-refZ);
 }
 hitCount=twitch?hitCount+1:0;
 bool motionConfirmed=(hitCount>=WAKE_CONFIRM_SAMPLES);

 if(!running){ if(motionConfirmed)startRunning(); return; }   // first movement starts the device

 if(motionConfirmed)lastMotion=n;
 moving=(fabsf(accG-1.0f)>0.12f||gyroDps>18);
 if(moving)lastMotion=n;

 if(fallState==NORMAL&&accG<0.55f){fallState=FREEFALL;freeAt=n;}
 if((fallState==FREEFALL&&n-freeAt<1500&&accG>2.7f)||(fallState==NORMAL&&accG>3.2f)){
   fallState=IMPACT_CHECK;impactAt=n;stillAt=0;
 }
 if(fallState==FREEFALL&&n-freeAt>=1500)fallState=NORMAL;
 if(fallState==IMPACT_CHECK){
   bool quiet=fabsf(accG-1.0f)<0.22f&&gyroDps<20;
   if(quiet){if(!stillAt)stillAt=n;if(n-stillAt>=8000){fallState=SUSPECTED;suspectAt=n;eventLatched=true;}}
   else {stillAt=0;if(n-impactAt>12000)fallState=NORMAL;}
 }
 if(fallState==SUSPECTED&&n-suspectAt>=20000)fallState=UNACKNOWLEDGED;

 // optional: go back to standby after a long period without movement (never during a fall event)
 if(STANDBY_AFTER_MS>0&&fallState==NORMAL&&n-lastMotion>STANDBY_AFTER_MS)stopRunning();
}
void touch(){
 static bool old=false; bool v=digitalRead(TOUCH_PIN);
 if(v&&!old){if(fallState==SUSPECTED||fallState==UNACKNOWLEDGED){fallState=NORMAL;eventLatched=false;}}
 old=v;
}
void health(){
 if(poxOK){pox.update();float h=pox.getHeartRate(),s=pox.getSpO2();if(h>=35&&h<=220)hr=h;if(s>=70&&s<=100)oxygen=s;}
 if(hr>=40&&hr<=180&&millis()-lastBase>1000&&!baselineReady){lastBase=millis();baselineSum+=hr;baselineCount++;if(baselineCount>=60){baseline=baselineSum/baselineCount;baselineReady=true;}}
 anomaly=(oxygen>0&&oxygen<92)||(baselineReady&&(hr>baseline+25||hr<baseline-20));
}
void draw(){
 if(!oledOK)return;
 oled.clearDisplay();oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
 // Header shows link state: W = Wi-Fi to server network, U = upload to server
 oled.setCursor(0,0);oled.printf("PC WB001 W:%s U:%s",WiFi.status()==WL_CONNECTED?"OK":"--",uploadEnabled?"ON":"--");
 oled.drawLine(0,11,127,11,SSD1306_WHITE);
 oled.setCursor(0,16);oled.printf("HR: %.0f BPM",hr);oled.setCursor(0,28);oled.printf("SpO2: %.0f%%",oxygen);
 oled.setCursor(0,40);oled.print("Fall: ");oled.println(fallText());oled.display();
}
void drawStandby(){
 if(!oledOK)return;
 oled.clearDisplay();oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
 oled.setCursor(0,0);oled.println("PulseConnect WB001");oled.drawLine(0,11,127,11,SSD1306_WHITE);
 oled.setCursor(0,24);oled.println("Standby");
 oled.setCursor(0,40);oled.println("Move to start");oled.display();
}

// ---------- Talking to the server (old phone running Flask in Termux) ----------
bool post(const char* path,const String& body,String& resp){
 if(WiFi.status()!=WL_CONNECTED)return false;
 HTTPClient h;h.begin(String(SERVER)+path);
 h.addHeader("Content-Type","application/json");h.addHeader("X-Token",API_TOKEN);h.setTimeout(1800);
 int c=h.POST(body);
 if(c>0)resp=h.getString();
 h.end();return c>=200&&c<300;
}
void registerDevice(){
 StaticJsonDocument<200>d;d["device_id"]=DEVICE_ID;d["name"]="PulseConnect Wristband";d["ip"]=WiFi.localIP().toString();d["firmware"]="1.2";
 String b,r;serializeJson(d,b);
 // The server replies with the current connect state, so a queued request auto-connects on registration.
 if(post("/api/register",b,r)){
   StaticJsonDocument<128>j;
   if(!deserializeJson(j,r))uploadEnabled=j["connect"]|false;
 }
}
void pollCommand(){
 if(WiFi.status()!=WL_CONNECTED)return;
 HTTPClient h;h.begin(String(SERVER)+"/api/command/"+DEVICE_ID);
 h.addHeader("X-Token",API_TOKEN);h.setTimeout(1500);int c=h.GET();
 if(c==200){StaticJsonDocument<128>d;if(!deserializeJson(d,h.getString()))uploadEnabled=d["connect"]|false;}
 h.end();
}
void sendData(){if(uploadEnabled){String r;post("/api/health",payload(),r);}}

// ---------- Endpoints the SERVER calls on the ESP32 ----------
bool authorized(){return ap.hasHeader("X-Token")&&ap.header("X-Token")==String(API_TOKEN);}
void handleConnect(){
 if(!authorized()){ap.send(401,"application/json","{\"error\":\"unauthorized\"}");return;}
 uploadEnabled=true;
 lastUpload=millis()-UPLOAD_MS;   // send the first reading on the very next loop
 Serial.println("Server connection request accepted");
 ap.send(200,"application/json","{\"ok\":true,\"connected\":true}");
}
void handleDisconnect(){
 if(!authorized()){ap.send(401,"application/json","{\"error\":\"unauthorized\"}");return;}
 uploadEnabled=false;
 Serial.println("Server requested disconnect");
 ap.send(200,"application/json","{\"ok\":true,\"connected\":false}");
}

void setup(){
 Serial.begin(115200);pinMode(TOUCH_PIN,INPUT);pinMode(RED_LED,OUTPUT);pinMode(GREEN_LED,OUTPUT);pinMode(MOTOR_PIN,OUTPUT);
 Wire.begin(SDA_PIN,SCL_PIN);Wire.setClock(100000);
 oledOK=oled.begin(SSD1306_SWITCHCAPVCC,0x3C);
 poxOK=pox.begin();if(poxOK)pox.setIRLedCurrent(MAX30100_LED_CURR_7_6MA);
 mpuOK=mpu.begin(0x69,&Wire);if(mpuOK){mpu.setAccelerometerRange(MPU6050_RANGE_8_G);mpu.setGyroRange(MPU6050_RANGE_500_DEG);mpu.setFilterBandwidth(MPU6050_BAND_21_HZ);}

 const char* keys[]={"X-Token"};ap.collectHeaders(keys,1);   // lets the handlers read the token
 ap.on("/",[]{ap.send_P(200,"text/html",PAGE);});
 ap.on("/status",[]{ap.send(200,"application/json",payload());});
 ap.on("/connect",HTTP_POST,handleConnect);
 ap.on("/disconnect",HTTP_POST,handleDisconnect);

 // Start in standby (Wi-Fi off, pulse sensor shut down, LEDs/motor off) until the first movement.
 // If the accelerometer is missing, start immediately so the device is not stuck waiting forever.
 WiFi.mode(WIFI_OFF);
 if(poxOK)pox.shutdown();
 if(oledOK)oled.dim(true);
 if(!mpuOK)startRunning();
}
void loop(){
 unsigned long n=millis();
 if(n-lastMpu>=20){lastMpu=n;movement();}

 if(!running){
   if(n-lastOled>=500){lastOled=n;drawStandby();}
   delay(5);
   return;
 }

 ap.handleClient();health();
 touch();setOutputs();
 if(n-lastOled>=500){lastOled=n;draw();}

 if(WiFi.status()==WL_CONNECTED){
   if(!wasUp){wasUp=true;lastRegister=n;registerDevice();}   // register immediately after (re)joining Wi-Fi
   if(n-lastRegister>=REGISTER_MS){lastRegister=n;registerDevice();}
   if(n-lastPoll>=POLL_MS){lastPoll=n;pollCommand();}
   if(n-lastUpload>=UPLOAD_MS){lastUpload=n;sendData();}
 } else wasUp=false;
 delay(2);
}
