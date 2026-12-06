#pragma once

// The device-settings form, served by TestInterfaceServer's /settings.
//
// A fragment substituted into a page rather than a page of its own, because
// until 2026-11-28 two web servers served it: this one and WiFiSetupServer's
// tabbed config page behind the access point, which went with the access
// point (designer docs/2026-11-18-device-settings.md decision 1). One string
// kept the two shells from drifting apart.
//
// Markup only, no <style>: the class names (form-group, hint, btn, message)
// were the config page's own, and /settings defines the same ones.

static const char DEVICE_SETTINGS_TAB_HTML[] PROGMEM = R"=====(
<div id="device-message" class="message"></div>
<div class="form-group">
<label for="dsOff">Idle after</label>
<input id="dsOff" type="number" min="0" max="86400" step="1" placeholder="15">
<div class="hint">Seconds without a touch (on the Knob, or a turn of its ring). 0 means never.
Values arriving over MQTT do not count as activity.</div>
</div>
<div class="form-group">
<label for="dsNight">Then</label>
<select id="dsNight"><option value="">Display off</option></select>
<div class="hint">Display off, or a screen of the project shown lit - a night screen with a
clock, say. A touch on it only wakes the device.</div>
</div>
<div class="form-group">
<label for="dsBright">Idle brightness</label>
<select id="dsBright"><option value="10">10 %</option><option value="25">25 %</option>
<option value="50">50 %</option><option value="100">100 %</option></select>
<div class="hint">How bright the night screen is, on a display that dims. The 4.3B and 7"
show it at full brightness.</div>
</div>
<div class="form-group">
<label for="dsIdle">On wake</label>
<select id="dsIdle"><option value="">Last screen</option></select>
<div class="hint">The screen a touch wakes the device to, and the one it shows at boot.
Last screen goes back to where it was; at boot, that is the project's first screen.</div>
<div id="dsNoProject" class="hint" style="display:none;color:#c62828">No project is
loaded right now, so the screen list is empty. Any screen already chosen is kept.</div>
</div>
<div class="form-group">
<label for="dsKeyboard">Keyboard</label>
<select id="dsKeyboard">
<option value="de-CH">German (Switzerland)</option>
<option value="de-DE">German (Germany)</option>
<option value="en-US">English (US)</option>
</select>
<div class="hint">The keys a text field opens: QWERTZ with &uuml; &ouml; &auml; (and &egrave; &eacute; &agrave;),
QWERTZ with &szlig;, or QWERTY.</div>
</div>
<button class="btn" onclick="deviceSettingsSave()">Save Device Settings</button>
)=====";

static const char DEVICE_SETTINGS_JS[] PROGMEM = R"=====(
function deviceSettingsMessage(type,text){
var m=document.getElementById('device-message');
m.className='message show '+type;
m.textContent=text;
setTimeout(function(){m.classList.remove('show')},5000);}
// A screen list with `none` first. A saved id belonging to a project that is
// not loaded right now (none installed yet, or another one) must stay
// selected rather than being quietly reset by a dropdown that cannot see it.
function deviceSettingsScreens(id,none,screens,chosen){
var sel=document.getElementById(id);
sel.innerHTML='';
var n=document.createElement('option');
n.value='';
n.textContent=none;
sel.appendChild(n);
var found=false;
screens.forEach(function(s){
var o=document.createElement('option');
o.value=s.id;
o.textContent=s.name?s.name:s.id;
sel.appendChild(o);
if(s.id===chosen){found=true}});
if(chosen&&!found){
var o=document.createElement('option');
o.value=chosen;
o.textContent=chosen+' (not in the installed project)';
sel.appendChild(o);}
sel.value=chosen?chosen:'';}
function deviceSettingsLoad(){
fetch('/api/device-settings').then(function(r){return r.json()}).then(function(d){
document.getElementById('dsOff').value=d.displayOffAfterSeconds;
// No keyboard stored yet: this browser's languages decide it, and the
// device keeps what they map to (DeviceSettings::adoptBrowserLanguages).
if(d.keyboardLayout){document.getElementById('dsKeyboard').value=d.keyboardLayout}
else{var lf=new FormData();
lf.append('browserLanguages',(navigator.languages&&navigator.languages.length?navigator.languages:[navigator.language||'']).join(','));
fetch('/api/device-settings',{method:'POST',body:lf}).then(function(){return fetch('/api/device-settings')})
.then(function(r){return r.json()}).then(function(k){if(k.keyboardLayout)document.getElementById('dsKeyboard').value=k.keyboardLayout})
.catch(function(){});}
var screens=d.screens||[];
deviceSettingsScreens('dsNight','Display off',screens,d.nightScreenId);
deviceSettingsScreens('dsIdle','Last screen',screens,d.idleScreenId);
document.getElementById('dsBright').value=String(d.idleBrightness||25);
document.getElementById('dsNoProject').style.display=screens.length?'none':'block';
}).catch(function(){
deviceSettingsMessage('error','Could not read the current settings')});}
function deviceSettingsSave(){
var f=new FormData();
f.append('displayOffAfterSeconds',document.getElementById('dsOff').value);
f.append('nightScreenId',document.getElementById('dsNight').value);
f.append('idleBrightness',document.getElementById('dsBright').value);
f.append('idleScreenId',document.getElementById('dsIdle').value);
f.append('keyboardLayout',document.getElementById('dsKeyboard').value);
fetch('/api/device-settings',{method:'POST',body:f})
.then(function(r){return r.json()})
.then(function(d){deviceSettingsMessage(d.success?'success':'error',d.message)})
.catch(function(){deviceSettingsMessage('error','Could not reach the device')});}
window.addEventListener('load',deviceSettingsLoad);
)=====";
