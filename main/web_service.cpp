#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <string>

#include "IRsend.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "esp_wps.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <ctime>

extern "C" bool web_learn_start(const char *name, const char *group);
extern "C" uint8_t crowir_get_brightness(void);
extern "C" esp_err_t crowir_set_brightness(uint8_t brightness);
extern "C" esp_err_t crowir_clear_all_buttons(void);

namespace {
constexpr char TAG[] = "ir_web";
constexpr gpio_num_t IR_TX = GPIO_NUM_46;
constexpr uint8_t MAX_COMMANDS = 16;
constexpr size_t MAX_TIMINGS = 1600;
struct StoredCommand { uint16_t frequency_hz; uint16_t timing_count; uint16_t timings[MAX_TIMINGS]; };
constexpr size_t HEADER_SIZE = offsetof(StoredCommand, timings);
httpd_handle_t server = nullptr;
IRsend sender(IR_TX);
bool wifi_ready = false;
bool ap_enabled = true;
bool station_connected = false;
bool pending_credentials = false;
bool station_reconfiguring = false;
uint8_t station_retries = 0;
char station_state[20] = "sem_rede";
char station_ssid[33] = {};
char pending_ssid[33] = {};
char pending_password[65] = {};

const char PAGE[] = R"HTML(<!doctype html><html lang="pt-br"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>CrowIR</title><style>
*{box-sizing:border-box}body{font:23px/1.5 system-ui;background:#10131a;color:#eef;margin:0;padding:16px;max-width:760px;margin:auto}h1{font-size:38px;line-height:1.2;color:#60ddcc;margin:12px 0}h2{font-size:30px;line-height:1.25}h3{font-size:25px;line-height:1.3}p{line-height:1.55}section{background:#1b202b;border-radius:16px;padding:22px;margin:16px 0}button,input,select{font:inherit;padding:16px;border-radius:12px;border:1px solid #566174;margin:7px}button{background:#277d74;color:white;cursor:pointer;min-height:64px;font-size:22px;font-weight:650}button:focus-visible,input:focus-visible,select:focus-visible{outline:3px solid #60ddcc;outline-offset:2px}.tabs{display:flex;gap:8px;position:sticky;top:0;background:#10131a;padding:8px 0;overflow-x:auto;z-index:2}.tabs button{flex:1 0 auto;font-size:20px;padding:14px 12px;min-height:60px}.cmd{display:flex;gap:8px;align-items:stretch;flex-wrap:wrap}.cmd-card{display:block;background:#252c38;border-radius:14px;margin:14px 0;padding:16px}.cmd-card .cmd-name{font-size:25px;font-weight:700;margin:2px 4px 8px}.cmd-card .hex{font:20px/1.6 ui-monospace,monospace;color:#baffd0;overflow-wrap:anywhere;margin:6px}.cmd-actions button{font-size:21px;min-height:60px}.muted{color:#d2d7e1}input,select{display:block;max-width:100%;background:#303746;color:white;min-height:64px;width:100%;font-size:22px}label{font-size:23px;font-weight:650}input[type=range]{height:56px;padding:8px;accent-color:#60ddcc}.setting-block{background:#252c38;border-radius:14px;padding:18px;margin:16px 0}.setting-block p{margin:8px 0 14px}#wifi_status{background:#303746;border-left:5px solid #60ddcc;border-radius:8px;padding:16px;font-size:22px;overflow-wrap:anywhere}.danger{background:#9b3441}
</style><h1>CrowIR</h1><nav class="tabs"><button onclick="showTab('commands')">Comandos IR</button><button onclick="showTab('settings')">Configuração</button><button onclick="showTab('webhooks')">Webhook</button></nav>
<section id="tab_commands"><h2>Escolha a pasta do controle</h2><select id="folder" onchange="renderCommands()"></select><div id="commands"></div><h3>Ler um comando</h3><input id="name" placeholder="Nome do botão"><input id="group" placeholder="Pasta (vazia = sem pasta)"><button onclick="learn()">Ler IR</button></section>
<section id="tab_settings" hidden><h2>Configuração</h2><div class="setting-block"><label for="brightness">Brilho da tela: <span id="brightness_value">180</span></label><input id="brightness" type="range" min="10" max="255" value="180" oninput="document.querySelector('#brightness_value').textContent=this.value" onchange="saveBrightness()"></div><div class="setting-block"><h3>Conectar à rede local</h3><p>Conecte o celular ao Wi-Fi CrowIR (senha <b>crowir00</b>) e informe os dados da rede da sua casa. O ponto de acesso CrowIR continua ativo durante a conexão.</p><p id="wifi_status">Verificando conexão...</p><label for="ssid">Nome da rede Wi-Fi</label><input id="ssid" autocomplete="off" placeholder="Digite o nome da rede"><label for="pass">Senha da rede</label><input id="pass" autocomplete="new-password" type="password" placeholder="Digite a senha"><button onclick="wifi()">Conectar à rede</button><button onclick="wps()">Conectar por WPS</button><p>Quando aparecer o endereço local, conecte o celular à mesma rede Wi-Fi e abra esse endereço. Se o portal não abrir sozinho, acesse <b>http://192.168.4.1</b>.</p></div><div class="setting-block"><h3>Ponto de acesso CrowIR</h3><button id="ap_toggle" onclick="toggleAP()">Desligar Wi-Fi AP</button><p>Desligar o ponto de acesso desconecta este celular. Para ligar novamente, use Configuração no StickS3.</p></div><div class="setting-block"><h3>Armazenamento</h3><button class="danger" onclick="clearAll()">Apagar todos os botões</button></div></section>
<section id="tab_webhooks" hidden><h2>Botões Webhook</h2><p class="muted">Cada botão chama uma URL externa quando acionado.</p><div id="hooks"></div><input id="hookname" placeholder="Nome do botão"><input id="hookurl" placeholder="URL HTTP ou HTTPS" size="32"><button onclick="addhook()">+ Criar botão webhook</button></section>
<script>
let allCommands=[],allHooks=[];
function showTab(name){for(const tab of ['commands','settings','webhooks'])document.querySelector('#tab_'+tab).hidden=tab!==name}
async function refreshStatus(){let s=await(await fetch('/api/status')).json(),el=document.querySelector('#wifi_status');if(s.connected){el.textContent='Conectado à rede '+s.ssid+'. Endereço local do CrowIR: http://'+s.ip+'. Conecte o celular à mesma rede para abrir esse endereço.'}else if(s.state==='conectando'||s.state==='reconectando'){el.textContent='Conectando à rede Wi-Fi... mantenha esta página aberta.'}else if(s.state==='falha'){el.textContent='Não conectou. Confira o nome e a senha, depois tente novamente. O ponto de acesso CrowIR continua ativo.'}else{el.textContent='CrowIR ainda não está conectado a uma rede local.'}}
async function refresh(){try{allCommands=await(await fetch('/api/commands')).json();let f=document.querySelector('#folder'),old=f.dataset.ready?f.value:null,groups=[...new Set(allCommands.map(c=>c.group).filter(g=>g))].sort((a,b)=>a.localeCompare(b));f.innerHTML='';for(let g of groups){let o=document.createElement('option');o.value=g;o.textContent=g;f.append(o)}let none=document.createElement('option');none.value='';none.textContent='Sem pasta';f.append(none);f.dataset.ready='1';f.value=old!==null&&[...groups,''].includes(old)?old:(groups[0]||'');renderCommands();allHooks=await(await fetch('/api/webhooks')).json();renderHooks();await refreshStatus()}catch(e){console.error('CrowIR',e)}}
function renderCommands(){let el=document.querySelector('#commands');el.innerHTML='';let selected=document.querySelector('#folder').value,items=allCommands.filter(c=>(c.group||'')===selected);if(!items.length){el.textContent='Nenhum comando nesta pasta.';return}for(let c of items){let card=document.createElement('div');card.className='cmd-card';let name=document.createElement('div');name.className='cmd-name';name.textContent=c.name;card.append(name);let hex=document.createElement('div');hex.className='hex';hex.textContent='Código: '+(c.hex||'HEX indisponível');card.append(hex);let actions=document.createElement('div');actions.className='cmd cmd-actions';let b=document.createElement('button');b.textContent='Enviar IR';b.onclick=async()=>{let r=await fetch('/api/ir/'+c.id,{method:'POST'});if(!r.ok)alert('Falha ao enviar: '+await r.text())};actions.append(b);let e=document.createElement('button');e.textContent='Editar';e.onclick=async()=>{let n=prompt('Nome',c.name),g=prompt('Pasta do controle (vazia para sem pasta)',c.group||'');if(n===null)return;let r=await fetch('/api/commands/'+c.id,{method:'PUT',headers:{'Content-Type':'application/json'},body:JSON.stringify({name:n,group:g||''})});if(!r.ok)alert('Falha ao editar: '+await r.text());await refresh()};actions.append(e);let x=document.createElement('button');x.textContent='Apagar';x.onclick=async()=>{if(!confirm('Apagar '+c.name+'?'))return;let r=await fetch('/api/commands/'+c.id,{method:'DELETE'});if(!r.ok)alert('Falha ao apagar: '+await r.text());await refresh()};actions.append(x);card.append(actions);el.append(card)}}
function renderHooks(){let el=document.querySelector('#hooks');el.innerHTML='';for(let w of allHooks){let row=document.createElement('div');row.className='cmd';let b=document.createElement('button');b.textContent=w.name+' ↗';b.onclick=async()=>{let r=await fetch('/api/webhook/'+w.id,{method:'POST'});if(!r.ok)alert('Falha no webhook: '+await r.text())};row.append(b);let e=document.createElement('button');e.textContent='Editar';e.onclick=async()=>{let n=prompt('Nome',w.name),u=prompt('URL',w.url);if(n===null||u===null)return;let r=await fetch('/api/webhook/'+w.id,{method:'PUT',headers:{'Content-Type':'application/json'},body:JSON.stringify({name:n,url:u})});if(!r.ok)alert('Falha ao editar: '+await r.text());await refresh()};row.append(e);let x=document.createElement('button');x.textContent='Apagar';x.onclick=async()=>{if(!confirm('Apagar webhook?'))return;let r=await fetch('/api/webhook/'+w.id,{method:'DELETE'});if(!r.ok)alert('Falha ao apagar: '+await r.text());await refresh()};row.append(x);el.append(row)}}
async function addhook(){let name=document.querySelector('#hookname').value,url=document.querySelector('#hookurl').value,r=await fetch('/api/webhooks',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name,url})});if(!r.ok)alert('Falha ao criar: '+await r.text());else{document.querySelector('#hookname').value='';document.querySelector('#hookurl').value='';await refresh()}}
async function learn(){let name=document.querySelector('#name').value||'Comando',group=document.querySelector('#group').value||'';let r=await fetch('/api/learn',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name,group})});if(r.ok){alert('Aponte o controle para o receptor e pressione o botão.');setTimeout(refresh,16000)}else alert('Falha na leitura: '+await r.text())}
async function wifi(){let r=await fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:document.querySelector('#ssid').value.trim(),password:document.querySelector('#pass').value})});if(!r.ok){alert('Falha ao iniciar conexão: '+await r.text());return}document.querySelector('#wifi_status').textContent='Tentando conectar... mantenha esta página aberta. O nome e a senha só serão guardados depois que o CrowIR conseguir um endereço IP.';await refreshStatus();let n=0,t=setInterval(async()=>{await refreshStatus();if(++n>=45)clearInterval(t)},1000)}
async function wps(){let r=await fetch('/api/wps',{method:'POST'});alert(r.ok?'WPS iniciado. Aperte o botão WPS do roteador.':'WPS falhou: '+await r.text())}
async function saveBrightness(){let value=Number(document.querySelector('#brightness').value),r=await fetch('/api/brightness',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({brightness:value})});if(!r.ok)alert('Falha ao mudar brilho: '+await r.text())}
async function clearAll(){if(!confirm('Apagar todos os comandos IR e botões webhook?'))return;let r=await fetch('/api/clear',{method:'POST'});if(!r.ok)alert('Falha ao apagar: '+await r.text());else{alert('Todos os botões foram apagados.');await refresh()}}
async function toggleAP(){let enabled=document.querySelector('#ap_toggle').dataset.enabled!=='true';let r=await fetch('/api/ap',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({enabled})});if(!r.ok){alert('Falha ao alterar Wi-Fi AP: '+await r.text());return}document.querySelector('#ap_toggle').textContent=enabled?'Desligar Wi-Fi AP':'Ligar Wi-Fi AP';document.querySelector('#ap_toggle').dataset.enabled=String(enabled);if(!enabled)document.querySelector('#wifi_status').textContent='Ponto de acesso desligado. Para reativar, use Configuração no StickS3.'}
async function loadSettings(){let s=await(await fetch('/api/settings')).json();document.querySelector('#brightness').value=s.brightness;document.querySelector('#brightness_value').textContent=s.brightness;let ap=document.querySelector('#ap_toggle');ap.dataset.enabled=String(s.ap);ap.textContent=s.ap?'Desligar Wi-Fi AP':'Ligar Wi-Fi AP'}
refresh();loadSettings();refreshStatus();setInterval(refreshStatus,2000);
</script></html>)HTML";

esp_err_t send_text(httpd_req_t *req, const char *s, const char *type="application/json") {
    httpd_resp_set_type(req, type); return httpd_resp_sendstr(req, s);
}
void captive_dns_task(void *) {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) vTaskDelete(nullptr);
    sockaddr_in local{}; local.sin_family=AF_INET; local.sin_port=htons(53); local.sin_addr.s_addr=htonl(INADDR_ANY);
    if (bind(fd,reinterpret_cast<sockaddr*>(&local),sizeof(local))<0) { close(fd); vTaskDelete(nullptr); }
    uint8_t packet[512];
    while (true) {
        sockaddr_in peer{}; socklen_t peer_len=sizeof(peer);
        int n=recvfrom(fd,packet,sizeof(packet),0,reinterpret_cast<sockaddr*>(&peer),&peer_len);
        if (n<17 || (packet[2]&0x80)) continue;
        size_t qend=12;
        while(qend<(size_t)n) {
            uint8_t label=packet[qend];
            if(label==0){qend++;break;}
            if((label&0xc0)==0xc0){qend+=2;break;}
            qend+=1+label;
        }
        if(qend+4>(size_t)n) continue;
        uint16_t qtype=(packet[qend]<<8)|packet[qend+1]; qend+=4;
        packet[2]=0x81; packet[3]=0x80; packet[4]=0; packet[5]=1;
        packet[6]=0; packet[7]=qtype==1?1:0; packet[8]=packet[9]=packet[10]=packet[11]=0;
        size_t out=qend;
        if(qtype==1) {
            const uint8_t answer[]={0xc0,0x0c,0,1,0,1,0,0,0,60,0,4,192,168,4,1};
            if(out+sizeof(answer)>sizeof(packet))continue;
            memcpy(packet+out,answer,sizeof(answer)); out+=sizeof(answer);
        }
        sendto(fd,packet,out,0,reinterpret_cast<sockaddr*>(&peer),peer_len);
    }
}
esp_err_t captive_redirect(httpd_req_t *req) { httpd_resp_set_status(req,"302 Found"); httpd_resp_set_hdr(req,"Location","http://192.168.4.1/"); httpd_resp_set_hdr(req,"Cache-Control","no-store"); return httpd_resp_send(req,nullptr,0); }
bool body_json(httpd_req_t *req, char *buf, size_t cap) {
    if(req->content_len<=0 || req->content_len>=cap) return false;
    int received=0;
    while(received<req->content_len){int n=httpd_req_recv(req,buf+received,req->content_len-received);if(n<=0)return false;received+=n;}
    buf[received]=0;return true;
}
bool json_string(const char *json,const char *key,char *out,size_t cap){
    char needle[40];snprintf(needle,sizeof(needle),"\"%s\"",key);const char *p=strstr(json,needle);if(!p)return false;p=strchr(p+strlen(needle),':');if(!p)return false;while(*++p==' '||*p=='\t');if(*p!='\"')return false;p++;size_t n=0;while(*p&&*p!='\"'&&n+1<cap){if(*p=='\\'&&p[1])p++;out[n++]=*p++;}if(*p!='\"')return false;out[n]=0;return true;
}
bool json_uint(const char *json,const char *key,unsigned *value){char needle[40];snprintf(needle,sizeof(needle),"\"%s\"",key);const char *p=strstr(json,needle);if(!p||(p=strchr(p+strlen(needle),':'))==nullptr)return false;char *end=nullptr;unsigned long n=strtoul(p+1,&end,10);if(end==p+1||n>255)return false;*value=static_cast<unsigned>(n);return true;}
bool json_bool(const char *json,const char *key,bool *value){char needle[40];snprintf(needle,sizeof(needle),"\"%s\"",key);const char *p=strstr(json,needle);if(!p||(p=strchr(p+strlen(needle),':'))==nullptr)return false;do{++p;}while(*p==' '||*p=='\t');if(!strncmp(p,"true",4)){*value=true;return true;}if(!strncmp(p,"false",5)){*value=false;return true;}return false;}
void json_escape(char *dst,size_t cap,const char *src){size_t n=0;while(*src&&n+2<cap){if(*src=='"'||*src=='\\')dst[n++]='\\';if((unsigned char)*src>=32)dst[n++]=*src;src++;}dst[n]=0;
}
bool uri_id(const char *uri, const char *prefix, unsigned *id) {
    if (strncmp(uri,prefix,strlen(prefix))) return false;
    char *end=nullptr;
    unsigned long v=strtoul(uri+strlen(prefix),&end,10);
    if (end==uri+strlen(prefix)||*end||v>=MAX_COMMANDS) return false;
    *id=(unsigned)v;
    return true;
}
esp_err_t erase_if_present(nvs_handle_t h,const char *key){esp_err_t e=nvs_erase_key(h,key);return e==ESP_ERR_NVS_NOT_FOUND?ESP_OK:e;}
esp_err_t get_command(unsigned id, StoredCommand *c) {
    nvs_handle_t h; esp_err_t e=nvs_open("ir_codes",NVS_READONLY,&h);if(e!=ESP_OK)return e;
    char k[8];snprintf(k,sizeof(k),"c%u",id);size_t n=sizeof(*c);e=nvs_get_blob(h,k,c,&n);nvs_close(h);
    if(e==ESP_OK&&(n<HEADER_SIZE||!c->timing_count||c->timing_count>MAX_TIMINGS||n!=HEADER_SIZE+c->timing_count*sizeof(uint16_t))) return ESP_ERR_INVALID_SIZE;
    return e;
}
void get_meta(unsigned id,char *name,size_t ns,char *group,size_t gs){
    nvs_handle_t h;if(nvs_open("ir_codes",NVS_READONLY,&h)!=ESP_OK){snprintf(name,ns,"Com%u",id);group[0]=0;return;}
    char k[8];snprintf(k,sizeof(k),"n%u",id);if(nvs_get_str(h,k,name,&ns)!=ESP_OK)snprintf(name,ns,"Com%u",id);
    snprintf(k,sizeof(k),"g%u",id);if(nvs_get_str(h,k,group,&gs)!=ESP_OK)group[0]=0;if(strcmp(group,"Controle")==0)group[0]=0;nvs_close(h);
}
esp_err_t index_handler(httpd_req_t *req){httpd_resp_set_hdr(req,"Cache-Control","no-store");return send_text(req,PAGE,"text/html; charset=utf-8");}
esp_err_t list_handler(httpd_req_t *req){
    nvs_handle_t h;uint8_t count=0;if(nvs_open("ir_codes",NVS_READONLY,&h)==ESP_OK){nvs_get_u8(h,"count",&count);nvs_close(h);}if(count>MAX_COMMANDS)count=MAX_COMMANDS;
    char *out=(char*)calloc(1,16384);if(!out)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");strcat(out,"[");for(unsigned i=0;i<count;i++){char n[40],g[40],hex[520]="",en[80],eg[80],row[760],key[8];get_meta(i,n,sizeof(n),g,sizeof(g));nvs_handle_t mh;if(nvs_open("ir_codes",NVS_READONLY,&mh)==ESP_OK){snprintf(key,sizeof(key),"h%u",i);size_t z=sizeof(hex);nvs_get_str(mh,key,hex,&z);nvs_close(mh);}json_escape(en,sizeof(en),n);json_escape(eg,sizeof(eg),g);snprintf(row,sizeof(row),"%s{\"id\":%u,\"name\":\"%s\",\"group\":\"%s\",\"hex\":\"%s\"}",i?",":"",i,en,eg,hex);strcat(out,row);}strcat(out,"]");esp_err_t e=send_text(req,out);free(out);return e;
}
esp_err_t send_ir_handler(httpd_req_t *req){unsigned id;if(!uri_id(req->uri,"/api/ir/",&id))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"id");StoredCommand c{};esp_err_t e=get_command(id,&c);if(e!=ESP_OK)return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"missing");sender.sendRaw(c.timings,c.timing_count,c.frequency_hz);return send_text(req,"{\"ok\":true}");}
esp_err_t edit_handler(httpd_req_t *req){unsigned id;if(!uri_id(req->uri,"/api/commands/",&id))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"id");char body[256],name[40],group[40];if(!body_json(req,body,sizeof(body))||!json_string(body,"name",name,sizeof(name)))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"json");if(!json_string(body,"group",group,sizeof(group)))group[0]=0;nvs_handle_t h=0;esp_err_t e=nvs_open("ir_codes",NVS_READWRITE,&h);char k[8];snprintf(k,sizeof(k),"n%u",id);if(e==ESP_OK)e=nvs_set_str(h,k,name);snprintf(k,sizeof(k),"g%u",id);if(e==ESP_OK)e=nvs_set_str(h,k,group);if(e==ESP_OK)e=nvs_commit(h);if(h)nvs_close(h);return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"nvs");}
esp_err_t delete_handler(httpd_req_t *req) {
    unsigned id;
    if(!uri_id(req->uri,"/api/commands/",&id)) return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"id");
    nvs_handle_t h;
    esp_err_t e=nvs_open("ir_codes",NVS_READWRITE,&h);
    if(e!=ESP_OK) return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"nvs");
    uint8_t count=0;
    e=nvs_get_u8(h,"count",&count);
    if(e!=ESP_OK||id>=count){nvs_close(h);return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"missing");}
    for(unsigned i=id;i+1<count&&e==ESP_OK;i++) {
        char from[8],to[8],name_from[8],name_to[8],group_from[8],group_to[8],hex_from[8],hex_to[8];
        snprintf(from,sizeof(from),"c%u",i+1);snprintf(to,sizeof(to),"c%u",i);
        snprintf(name_from,sizeof(name_from),"n%u",i+1);snprintf(name_to,sizeof(name_to),"n%u",i);
        snprintf(group_from,sizeof(group_from),"g%u",i+1);snprintf(group_to,sizeof(group_to),"g%u",i);
        snprintf(hex_from,sizeof(hex_from),"h%u",i+1);snprintf(hex_to,sizeof(hex_to),"h%u",i);
        size_t blob_size=0;e=nvs_get_blob(h,from,nullptr,&blob_size);
        void *blob=e==ESP_OK?malloc(blob_size):nullptr;
        if(e==ESP_OK&&!blob)e=ESP_ERR_NO_MEM;
        if(e==ESP_OK)e=nvs_get_blob(h,from,blob,&blob_size);
        if(e==ESP_OK)e=nvs_set_blob(h,to,blob,blob_size);
        free(blob);
        char value[40];size_t len=sizeof(value);
        if(e==ESP_OK){esp_err_t m=nvs_get_str(h,name_from,value,&len);if(m==ESP_OK)e=nvs_set_str(h,name_to,value);else if(m==ESP_ERR_NVS_NOT_FOUND)e=erase_if_present(h,name_to);else e=m;}
        len=sizeof(value);
        if(e==ESP_OK){esp_err_t m=nvs_get_str(h,group_from,value,&len);if(m==ESP_OK)e=nvs_set_str(h,group_to,value);else if(m==ESP_ERR_NVS_NOT_FOUND)e=erase_if_present(h,group_to);else e=m;}
        char hex_value[520];len=sizeof(hex_value);
        if(e==ESP_OK){esp_err_t m=nvs_get_str(h,hex_from,hex_value,&len);if(m==ESP_OK)e=nvs_set_str(h,hex_to,hex_value);else if(m==ESP_ERR_NVS_NOT_FOUND)e=erase_if_present(h,hex_to);else e=m;}
    }
    char key[8];
    if(e==ESP_OK){snprintf(key,sizeof(key),"c%u",count-1);e=nvs_erase_key(h,key);}
    if(e==ESP_OK){snprintf(key,sizeof(key),"n%u",count-1);e=erase_if_present(h,key);}
    if(e==ESP_OK){snprintf(key,sizeof(key),"g%u",count-1);e=erase_if_present(h,key);}
    if(e==ESP_OK){snprintf(key,sizeof(key),"h%u",count-1);e=erase_if_present(h,key);}
    if(e==ESP_OK)e=nvs_set_u8(h,"count",count-1);
    if(e==ESP_OK)e=nvs_commit(h);
    nvs_close(h);
    return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));
}
esp_err_t wifi_handler(httpd_req_t *req)
{
    char body[256], ssid[33], password[65];
    if (!body_json(req, body, sizeof(body)) ||
        !json_string(body, "ssid", ssid, sizeof(ssid)) || !ssid[0])
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid");
    if (!json_string(body, "password", password, sizeof(password))) password[0] = 0;
    const size_t password_length = strlen(password);
    if (password_length != 0 && (password_length < 8 || password_length > 63))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "password must be empty or 8-63 chars");

    wifi_config_t config{};
    strlcpy(reinterpret_cast<char *>(config.sta.ssid), ssid, sizeof(config.sta.ssid));
    strlcpy(reinterpret_cast<char *>(config.sta.password), password, sizeof(config.sta.password));
    strlcpy(pending_ssid, ssid, sizeof(pending_ssid));
    strlcpy(pending_password, password, sizeof(pending_password));
    station_retries = 0;
    station_connected = false;
    pending_credentials = true;
    wifi_ready = true;
    strlcpy(station_state, "conectando", sizeof(station_state));

    station_reconfiguring = true;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err == ESP_OK) err = esp_wifi_connect();
    station_reconfiguring = false;
    if (err != ESP_OK) {
        pending_credentials = false;
        strlcpy(station_state, "erro", sizeof(station_state));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    return send_text(req, "{\"ok\":true,\"state\":\"conectando\"}");
}

void wifi_event_handler(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base != WIFI_EVENT) return;
    if (id == WIFI_EVENT_STA_DISCONNECTED) {
        station_connected = false;
        if (station_reconfiguring) {
            strlcpy(station_state, "conectando", sizeof(station_state));
            return;
        }
        if (wifi_ready && station_retries < 5) {
            ++station_retries;
            strlcpy(station_state, "reconectando", sizeof(station_state));
            esp_wifi_connect();
        } else {
            pending_credentials = false;
            strlcpy(station_state, "falha", sizeof(station_state));
        }
    } else if (id == WIFI_EVENT_STA_WPS_ER_SUCCESS) {
        auto *result = static_cast<wifi_event_sta_wps_er_success_t *>(data);
        if (result && result->ap_cred_cnt) {
            strlcpy(pending_ssid, reinterpret_cast<char *>(result->ap_cred[0].ssid), sizeof(pending_ssid));
            strlcpy(pending_password, reinterpret_cast<char *>(result->ap_cred[0].passphrase), sizeof(pending_password));
            wifi_config_t config{};
            strlcpy(reinterpret_cast<char *>(config.sta.ssid), pending_ssid, sizeof(config.sta.ssid));
            strlcpy(reinterpret_cast<char *>(config.sta.password), pending_password, sizeof(config.sta.password));
            pending_credentials = true;
            wifi_ready = true;
            station_retries = 0;
            strlcpy(station_state, "conectando", sizeof(station_state));
            esp_wifi_set_config(WIFI_IF_STA, &config);
            esp_wifi_connect();
        }
        esp_wifi_wps_disable();
    }
}

void ip_event_handler(void *, esp_event_base_t, int32_t, void *data)
{
    if (!data) return;
    auto *event = static_cast<ip_event_got_ip_t *>(data);
    station_connected = true;
    station_retries = 0;
    strlcpy(station_state, "conectado", sizeof(station_state));
    if (!pending_credentials) return;
    nvs_handle_t handle;
    if (nvs_open("wifi_cfg", NVS_READWRITE, &handle) == ESP_OK) {
        esp_err_t err = nvs_set_str(handle, "ssid", pending_ssid);
        if (err == ESP_OK) err = nvs_set_str(handle, "pass", pending_password);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
        if (err == ESP_OK) strlcpy(station_ssid, pending_ssid, sizeof(station_ssid));
        else ESP_LOGE(TAG, "Could not save Wi-Fi credentials: %s", esp_err_to_name(err));
    }
    pending_credentials = false;
    ESP_LOGI(TAG, "Connected to Wi-Fi; address: " IPSTR, IP2STR(&event->ip_info.ip));
}
esp_err_t wps_handler(httpd_req_t *req){esp_wps_config_t config=WPS_CONFIG_INIT_DEFAULT(WPS_TYPE_PBC);esp_err_t e=esp_wifi_wps_enable(&config);if(e==ESP_OK)e=esp_wifi_wps_start();return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));}
esp_err_t start_wps(){esp_wps_config_t config=WPS_CONFIG_INIT_DEFAULT(WPS_TYPE_PBC);esp_err_t e=esp_wifi_wps_enable(&config);if(e==ESP_OK)e=esp_wifi_wps_start();return e;}
esp_err_t learn_handler(httpd_req_t *req){char body[256],name[40],group[40];if(!body_json(req,body,sizeof(body))||!json_string(body,"name",name,sizeof(name)))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"json");if(!json_string(body,"group",group,sizeof(group)))group[0]=0;return web_learn_start(name,group)?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"busy or full");}
esp_err_t settings_handler(httpd_req_t *req){char out[80];snprintf(out,sizeof(out),"{\"brightness\":%u,\"ap\":%s}",crowir_get_brightness(),ap_enabled?"true":"false");return send_text(req,out);}
esp_err_t ap_handler(httpd_req_t *req){if(req->method==HTTP_GET){return send_text(req,ap_enabled?"{\"enabled\":true}":"{\"enabled\":false}");}char body[80];bool enabled;if(!body_json(req,body,sizeof(body))||!json_bool(body,"enabled",&enabled))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"enabled");esp_err_t e=send_text(req,"{\"ok\":true}");if(e==ESP_OK){auto task=[](void *arg){const bool state=reinterpret_cast<uintptr_t>(arg)!=0;vTaskDelay(pdMS_TO_TICKS(500));esp_err_t result=esp_wifi_set_mode(state?WIFI_MODE_APSTA:WIFI_MODE_STA);if(result==ESP_OK)ap_enabled=state;vTaskDelete(nullptr);};if(xTaskCreate(task,"ap_switch",2048,reinterpret_cast<void*>(static_cast<uintptr_t>(enabled)),3,nullptr)!=pdPASS)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"task");}return e;}
esp_err_t brightness_handler(httpd_req_t *req){char body[128];unsigned value;if(!body_json(req,body,sizeof(body))||!json_uint(body,"brightness",&value)||value<10)return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"brightness");esp_err_t e=crowir_set_brightness(static_cast<uint8_t>(value));return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));}
esp_err_t clear_handler(httpd_req_t *req){esp_err_t e=crowir_clear_all_buttons();return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));}
esp_err_t hooks_list(httpd_req_t *req){nvs_handle_t h;uint8_t count=0;if(nvs_open("webhooks",NVS_READONLY,&h)==ESP_OK){nvs_get_u8(h,"count",&count);nvs_close(h);}char out[4600]="[";for(unsigned i=0;i<count&&i<8;i++){char k[8],name[40],url[200],en[80],eu[400],row[520];snprintf(k,sizeof(k),"n%u",i);size_t z=sizeof(name);if(nvs_open("webhooks",NVS_READONLY,&h)!=ESP_OK)break;nvs_get_str(h,k,name,&z);snprintf(k,sizeof(k),"u%u",i);z=sizeof(url);nvs_get_str(h,k,url,&z);nvs_close(h);json_escape(en,sizeof(en),name);json_escape(eu,sizeof(eu),url);snprintf(row,sizeof(row),"%s{\"id\":%u,\"name\":\"%s\",\"url\":\"%s\"}",i?",":"",i,en,eu);strcat(out,row);}strcat(out,"]");return send_text(req,out);}
esp_err_t hook_create(httpd_req_t *req){char body[300],name[40],url[200];if(!body_json(req,body,sizeof(body))||!json_string(body,"name",name,sizeof(name))||!json_string(body,"url",url,sizeof(url)))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"json");if(strncmp(url,"http://",7)&&strncmp(url,"https://",8))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"url");nvs_handle_t h=0;esp_err_t e=nvs_open("webhooks",NVS_READWRITE,&h);uint8_t count=0;if(e==ESP_OK)nvs_get_u8(h,"count",&count);if(e==ESP_OK&&count>=8)e=ESP_ERR_NO_MEM;char k[8];snprintf(k,sizeof(k),"n%u",count);if(e==ESP_OK)e=nvs_set_str(h,k,name);snprintf(k,sizeof(k),"u%u",count);if(e==ESP_OK)e=nvs_set_str(h,k,url);if(e==ESP_OK)e=nvs_set_u8(h,"count",count+1);if(e==ESP_OK)e=nvs_commit(h);if(h)nvs_close(h);return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"storage");}
esp_err_t hook_edit(httpd_req_t *req){unsigned id;if(!uri_id(req->uri,"/api/webhook/",&id))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"id");char body[300],name[40],url[200];if(!body_json(req,body,sizeof(body))||!json_string(body,"name",name,sizeof(name))||!json_string(body,"url",url,sizeof(url))||(strncmp(url,"http://",7)&&strncmp(url,"https://",8)))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"json");nvs_handle_t h=0;esp_err_t e=nvs_open("webhooks",NVS_READWRITE,&h);char k[8];snprintf(k,sizeof(k),"n%u",id);if(e==ESP_OK)e=nvs_set_str(h,k,name);snprintf(k,sizeof(k),"u%u",id);if(e==ESP_OK)e=nvs_set_str(h,k,url);if(e==ESP_OK)e=nvs_commit(h);if(h)nvs_close(h);return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"nvs");}
esp_err_t hook_fire(httpd_req_t *req){unsigned id;if(!uri_id(req->uri,"/api/webhook/",&id))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"id");nvs_handle_t h=0;esp_err_t e=nvs_open("webhooks",NVS_READONLY,&h);char key[8],url[200];size_t n=sizeof(url);snprintf(key,sizeof(key),"u%u",id);if(e==ESP_OK)e=nvs_get_str(h,key,url,&n);if(h)nvs_close(h);if(e!=ESP_OK)return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"missing");esp_http_client_config_t c{};c.url=url;c.timeout_ms=5000;c.disable_auto_redirect=false;c.crt_bundle_attach=esp_crt_bundle_attach;esp_http_client_handle_t client=esp_http_client_init(&c);if(!client)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"client");e=esp_http_client_perform(client);esp_http_client_cleanup(client);return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,esp_err_to_name(e));}
esp_err_t hook_delete(httpd_req_t *req){unsigned id;if(!uri_id(req->uri,"/api/webhook/",&id))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"id");nvs_handle_t h;if(nvs_open("webhooks",NVS_READWRITE,&h)!=ESP_OK)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"nvs");uint8_t count=0;nvs_get_u8(h,"count",&count);if(id>=count){nvs_close(h);return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"missing");}for(unsigned i=id;i+1<count;i++){char a[8],b[8],val[200];size_t z;snprintf(a,sizeof(a),"n%u",i+1);snprintf(b,sizeof(b),"n%u",i);z=sizeof(val);if(nvs_get_str(h,a,val,&z)==ESP_OK)nvs_set_str(h,b,val);snprintf(a,sizeof(a),"u%u",i+1);snprintf(b,sizeof(b),"u%u",i);z=sizeof(val);if(nvs_get_str(h,a,val,&z)==ESP_OK)nvs_set_str(h,b,val);}char key[8];snprintf(key,sizeof(key),"n%u",count-1);nvs_erase_key(h,key);snprintf(key,sizeof(key),"u%u",count-1);nvs_erase_key(h,key);nvs_set_u8(h,"count",count-1);esp_err_t e=nvs_commit(h);nvs_close(h);return e==ESP_OK?send_text(req,"{\"ok\":true}"):httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"nvs");}
esp_err_t status_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_netif_ip_info_t info{};
    char ip[20] = "";
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (station_connected && netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr)
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    char escaped_ssid[80];
    json_escape(escaped_ssid, sizeof(escaped_ssid), station_ssid);
    char out[256];
    snprintf(out, sizeof(out),
             "{\"connected\":%s,\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"ap_ip\":\"192.168.4.1\"}",
             station_connected ? "true" : "false", station_state, escaped_ssid, ip);
    return send_text(req, out);
}
void register_uri(const char *uri,httpd_method_t method,esp_err_t(*handler)(httpd_req_t*)){httpd_uri_t u{};u.uri=uri;u.method=method;u.handler=handler;httpd_register_uri_handler(server,&u);}
}

extern "C" esp_err_t crowir_start_wps(void){return start_wps();}
extern "C" bool crowir_get_ap_enabled(void){return ap_enabled;}
extern "C" esp_err_t crowir_set_ap_enabled(bool enabled){esp_err_t e=esp_wifi_set_mode(enabled?WIFI_MODE_APSTA:WIFI_MODE_STA);if(e==ESP_OK)ap_enabled=enabled;return e;}
extern "C" uint8_t crowir_get_webhook_count(void){nvs_handle_t h;uint8_t count=0;if(nvs_open("webhooks",NVS_READONLY,&h)==ESP_OK){nvs_get_u8(h,"count",&count);nvs_close(h);}return count>8?8:count;}
extern "C" esp_err_t crowir_get_webhook_name(uint8_t id,char *name,size_t size){nvs_handle_t h;esp_err_t e=nvs_open("webhooks",NVS_READONLY,&h);if(e!=ESP_OK)return e;char key[8];snprintf(key,sizeof(key),"n%u",id);e=nvs_get_str(h,key,name,&size);nvs_close(h);return e;}
extern "C" esp_err_t crowir_send_webhook(uint8_t id){nvs_handle_t h;esp_err_t e=nvs_open("webhooks",NVS_READONLY,&h);if(e!=ESP_OK)return e;char key[8],url[200];size_t size=sizeof(url);snprintf(key,sizeof(key),"u%u",id);e=nvs_get_str(h,key,url,&size);nvs_close(h);if(e!=ESP_OK)return e;esp_http_client_config_t config{};config.url=url;config.timeout_ms=5000;config.crt_bundle_attach=esp_crt_bundle_attach;esp_http_client_handle_t client=esp_http_client_init(&config);if(!client)return ESP_FAIL;e=esp_http_client_perform(client);esp_http_client_cleanup(client);return e;}
extern "C" void web_service_start(void){
    esp_err_t init_err=esp_netif_init();if(init_err!=ESP_OK&&init_err!=ESP_ERR_INVALID_STATE)ESP_ERROR_CHECK(init_err);init_err=esp_event_loop_create_default();if(init_err!=ESP_OK&&init_err!=ESP_ERR_INVALID_STATE)ESP_ERROR_CHECK(init_err);esp_netif_create_default_wifi_ap();esp_netif_create_default_wifi_sta();
    wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();ESP_ERROR_CHECK(esp_wifi_init(&init));ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    setenv("TZ","BRT3",1);tzset();
    const esp_sntp_config_t time_config=ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t time_err=esp_netif_sntp_init(&time_config);
    if(time_err!=ESP_OK&&time_err!=ESP_ERR_INVALID_STATE)ESP_LOGW(TAG,"SNTP init: %s",esp_err_to_name(time_err));
    wifi_config_t ap{};strcpy((char*)ap.ap.ssid,"CrowIR");strcpy((char*)ap.ap.password,"crowir00");ap.ap.ssid_len=strlen("CrowIR");ap.ap.channel=1;ap.ap.max_connection=4;ap.ap.authmode=WIFI_AUTH_WPA2_PSK;ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP,&ap));
    esp_netif_t *ap_netif=esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if(ap_netif){esp_netif_ip_info_t ap_info{};esp_netif_get_ip_info(ap_netif,&ap_info);esp_netif_dns_info_t dns{};dns.ip.type=ESP_IPADDR_TYPE_V4;dns.ip.u_addr.ip4=ap_info.ip;esp_netif_set_dns_info(ap_netif,ESP_NETIF_DNS_MAIN,&dns);uint8_t offer_dns=0x02;esp_netif_dhcps_stop(ap_netif);esp_netif_dhcps_option(ap_netif,ESP_NETIF_OP_SET,ESP_NETIF_DOMAIN_NAME_SERVER,&offer_dns,sizeof(offer_dns));esp_netif_dhcps_start(ap_netif);}
    wifi_config_t sta{};
    nvs_handle_t h;
    if(nvs_open("wifi_cfg",NVS_READONLY,&h)==ESP_OK){
        char saved_pass[65];size_t n=sizeof(station_ssid);
        if(nvs_get_str(h,"ssid",station_ssid,&n)==ESP_OK&&station_ssid[0]){
            n=sizeof(saved_pass);if(nvs_get_str(h,"pass",saved_pass,&n)!=ESP_OK)saved_pass[0]=0;
            strlcpy(reinterpret_cast<char*>(sta.sta.ssid),station_ssid,sizeof(sta.sta.ssid));
            strlcpy(reinterpret_cast<char*>(sta.sta.password),saved_pass,sizeof(sta.sta.password));
            wifi_ready=true;strlcpy(station_state,"conectando",sizeof(station_state));
        }
        nvs_close(h);
    }
    if(wifi_ready)ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA,&sta));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,wifi_event_handler,nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT,IP_EVENT_STA_GOT_IP,ip_event_handler,nullptr));
    ESP_ERROR_CHECK(esp_wifi_start());
    if(wifi_ready)ESP_ERROR_CHECK(esp_wifi_connect());
    sender.begin();httpd_config_t cfg=HTTPD_DEFAULT_CONFIG();cfg.max_uri_handlers=24;cfg.uri_match_fn=httpd_uri_match_wildcard;ESP_ERROR_CHECK(httpd_start(&server,&cfg));register_uri("/",HTTP_GET,index_handler);register_uri("/api/commands",HTTP_GET,list_handler);register_uri("/api/wifi",HTTP_POST,wifi_handler);register_uri("/api/wps",HTTP_POST,wps_handler);register_uri("/api/learn",HTTP_POST,learn_handler);register_uri("/api/status",HTTP_GET,status_handler);register_uri("/api/settings",HTTP_GET,settings_handler);register_uri("/api/brightness",HTTP_POST,brightness_handler);register_uri("/api/clear",HTTP_POST,clear_handler);register_uri("/api/ap",HTTP_GET,ap_handler);register_uri("/api/ap",HTTP_POST,ap_handler);register_uri("/api/webhooks",HTTP_GET,hooks_list);register_uri("/api/webhooks",HTTP_POST,hook_create);
    // URI wildcards cover command ids, including calls from external automation.
    httpd_uri_t u{};u.uri="/api/ir/*";u.method=HTTP_POST;u.handler=send_ir_handler;httpd_register_uri_handler(server,&u);u.uri="/api/commands/*";u.method=HTTP_PUT;u.handler=edit_handler;httpd_register_uri_handler(server,&u);u.method=HTTP_DELETE;u.handler=delete_handler;httpd_register_uri_handler(server,&u);
    u.uri="/api/webhook/*";u.method=HTTP_POST;u.handler=hook_fire;httpd_register_uri_handler(server,&u);u.method=HTTP_PUT;u.handler=hook_edit;httpd_register_uri_handler(server,&u);u.method=HTTP_DELETE;u.handler=hook_delete;httpd_register_uri_handler(server,&u);
    register_uri("/*",HTTP_GET,captive_redirect);
    register_uri("/*",HTTP_HEAD,captive_redirect);
    xTaskCreate(captive_dns_task,"captive_dns",3072,nullptr,4,nullptr);
    ESP_LOGI(TAG,"Portal: http://192.168.4.1 | Wi-Fi AP CrowIR | senha: crowir00");
}
