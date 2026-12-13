/**
 * ============================================================
 *  web_page.h —— 配网页面的 HTML（全部塞在固件里）
 * ------------------------------------------------------------
 *  为什么不用 LittleFS 放页面：
 *    页面只有一个、不到 10KB，链接进 .rodata 就完事。放文件系统会多出
 *    "文件被磨损失败 / 烧录没带 SPIFFS 镜像 / 分区表没留空间"三种新故障，
 *    而这三种故障的表现都是"网页打不开"，排查成本远高于省下的那点 Flash。
 *
 *  页面只做三件事：读 /info 回填 → 调 /scan 列 WiFi → 调 /test、/save。
 *  所有字段校验都在固件里再做一遍，前端校验只是省一次往返。
 * ============================================================
 */
#pragma once

static const char PAGE_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#EEF2F7">
<title>X2D 监控屏 · 配网</title>
<style>
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{margin:0;background:#EEF2F7;color:#1F2933;
 font:16px/1.5 -apple-system,BlinkMacSystemFont,"Segoe UI","PingFang SC","Microsoft YaHei",sans-serif}
.wrap{max-width:480px;margin:0 auto;padding:18px 16px 44px}
header{padding:6px 2px 18px}
h1{font-size:22px;margin:0 0 4px;letter-spacing:.01em}
.sub{color:#7B8794;font-size:13px}
.card{background:#fff;border-radius:16px;padding:16px 16px 18px;margin-bottom:14px;
 box-shadow:0 1px 2px rgba(31,41,51,.05),0 10px 26px -14px rgba(31,41,51,.22)}
.card h2{font-size:12px;font-weight:600;color:#7B8794;letter-spacing:.08em;margin:0 0 14px}
label{display:block;font-size:13px;color:#7B8794;margin:14px 0 6px}
label.top{margin-top:0}
input{width:100%;height:46px;padding:0 14px;border:1px solid #D5DCE5;border-radius:10px;
 background:#F8FAFC;font-size:16px;color:#1F2933;outline:none;transition:.15s;font-family:inherit}
input:focus{border-color:#3B82F6;background:#fff;box-shadow:0 0 0 3px rgba(59,130,246,.12)}
input::placeholder{color:#AEB8C4}
.row{display:flex;gap:8px}
.row input{flex:1;min-width:0}
button{font:inherit;border:0;border-radius:10px;cursor:pointer;transition:.12s}
button:active{transform:translateY(1px)}
.mini{height:46px;padding:0 14px;background:#E9EFF8;color:#3B82F6;font-size:14px;font-weight:600;white-space:nowrap}
.list{list-style:none;margin:8px 0 0;padding:0;border:1px solid #E3E9F0;border-radius:10px;
 overflow-y:auto;max-height:236px;display:none;background:#fff}
.list.on{display:block}
.list li{padding:12px 14px;display:flex;justify-content:space-between;align-items:center;gap:10px;
 font-size:14px;border-bottom:1px solid #EEF2F7}
.list li:last-child{border-bottom:0}
.list li:active{background:#F1F5FA}
.list .m{color:#9AA5B1;font-size:12px;white-space:nowrap}
.tip{color:#9AA5B1;font-size:12px;margin-top:9px;line-height:1.5}
.tip.off{display:none}
.btns{display:flex;gap:10px}
.btns button{flex:1;height:52px;font-size:16px;font-weight:600}
#test{background:#E9F8EF;color:#15A34A;border:1px solid #C4EBD3}
#test:active{background:#DCF3E5}
#save{background:#22C55E;color:#fff;box-shadow:0 8px 18px -10px rgba(34,197,94,.9)}
button:disabled{opacity:.5;transform:none}
.res{margin:0 0 12px;padding:12px 14px;border-radius:12px;font-size:14px;line-height:1.5;display:none}
.res.on{display:block}
.res.ok{background:#E9F8EF;color:#15803D}
.res.bad{background:#FDECEC;color:#B91C1C}
.res.wait{background:#EDF3FF;color:#1D4ED8}
.hint{color:#8D99A6;font-size:12px;line-height:1.7;margin:20px 4px 0}
.hint b{color:#5B6672}
.done{text-align:center;padding:56px 24px}
.done .ic{font-size:44px;line-height:1}
.done h1{margin:14px 0 8px}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <h1>配网</h1>
    <div class="sub">X2D 监控屏 · 热点 <span id="ap">读取中…</span></div>
  </header>

  <section class="card">
    <h2>① 家里的 WiFi</h2>
    <label class="top" for="ssid">WiFi 名称（只支持 2.4G）</label>
    <div class="row">
      <input id="ssid" autocomplete="off" autocapitalize="off" spellcheck="false" placeholder="选择或手动输入">
      <button class="mini" id="scan" type="button">扫描</button>
    </div>
    <ul class="list" id="list"></ul>
    <div class="tip" id="scanTip">扫描会把周围 2.4G 网络列出来，约 10 秒。</div>
    <label for="pass">WiFi 密码</label>
    <div class="row">
      <input id="pass" type="password" autocomplete="off" placeholder="WiFi 密码">
      <button class="mini" id="eye" type="button">显示</button>
    </div>
  </section>

  <section class="card">
    <h2>② 打印机</h2>
    <label class="top" for="ip">打印机 IP</label>
    <input id="ip" inputmode="decimal" autocomplete="off" placeholder="192.168.1.42">
    <label for="sn">序列号</label>
    <input id="sn" autocomplete="off" autocapitalize="characters" spellcheck="false" placeholder="01P00A123456789">
    <label for="code">局域网访问码</label>
    <input id="code" autocomplete="off" autocapitalize="characters" spellcheck="false" placeholder="8 位">
  </section>

  <div class="res" id="res"></div>

  <div class="btns">
    <button id="test" type="button">测试连接</button>
    <button id="save" type="button">保存并重启</button>
  </div>

  <p class="hint">
    「测试连接」会先连你家 WiFi，再敲一次打印机的 8883 端口并试登录，
    所以能区分<b>密码错</b>、<b>IP 错</b>和<b>访问码错</b>。绿字出现再保存最稳。<br>
    打印机那边要先打开<b>局域网模式</b>（设置 → 网络），否则访问码怎么填都不对。
  </p>
</div>

<script>
(function(){
  var $ = function(id){ return document.getElementById(id); };
  var res = $('res');
  var KEYS = ['ssid','pass','ip','sn','code'];

  function say(html, cls){ res.className = 'res on ' + cls; res.innerHTML = html; }
  function quiet(){ res.className = 'res'; }
  function lock(on){ ['test','save','scan'].forEach(function(id){ $(id).disabled = on; }); }

  function form(){
    var p = new URLSearchParams();
    KEYS.forEach(function(k){ p.append(k, $(k).value.trim()); });
    return p.toString();
  }

  function post(path){
    return fetch(path, {
      method:'POST',
      headers:{'Content-Type':'application/x-www-form-urlencoded'},
      body: form()
    }).then(function(r){ return r.json(); });
  }

  // ---- 回填当前配置 ----
  fetch('/info').then(function(r){ return r.json(); }).then(function(d){
    $('ap').textContent = d.ap || '';
    $('ssid').value = d.ssid || '';
    $('ip').value   = d.ip   || '';
    $('sn').value   = d.sn   || '';
    $('code').value = d.code || '';
    if (d.saved) $('pass').placeholder = '已保存，留空则不改';
  }).catch(function(){ $('ap').textContent = ''; });

  // ---- 扫描 ----
  $('scan').onclick = function(){
    quiet();
    var btn = this;
    btn.disabled = true; btn.textContent = '扫描中';
    $('scanTip').className = 'tip';
    $('scanTip').textContent = '正在扫描，约 10 秒…';
    fetch('/scan').then(function(r){ return r.json(); }).then(function(a){
      var ul = $('list');
      ul.innerHTML = '';
      if (!a || !a.length){
        var li = document.createElement('li');
        li.innerHTML = '<span class="m">没扫到 2.4G 网络，手动输入名字吧</span>';
        ul.appendChild(li);
      } else {
        a.forEach(function(n){
          var li = document.createElement('li');
          var name = document.createElement('span');
          name.textContent = n.ssid;
          var meta = document.createElement('span');
          meta.className = 'm';
          meta.textContent = n.rssi + ' dBm';
          li.appendChild(name); li.appendChild(meta);
          li.onclick = function(){ $('ssid').value = n.ssid; ul.className = 'list'; };
          ul.appendChild(li);
        });
      }
      ul.className = 'list on';
      $('scanTip').className = 'tip off';
    }).catch(function(){
      say('扫描失败，请手动输入 WiFi 名称', 'bad');
    }).then(function(){
      btn.disabled = false; btn.textContent = '扫描';
    });
  };

  // ---- 密码显隐 ----
  $('eye').onclick = function(){
    var p = $('pass');
    if (p.type === 'password'){ p.type = 'text'; this.textContent = '隐藏'; }
    else { p.type = 'password'; this.textContent = '显示'; }
  };

  // ---- 测试连接 ----
  $('test').onclick = function(){
    if (!$('ssid').value.trim()){ say('先填 WiFi 名称', 'bad'); return; }
    lock(true);
    say('正在连接 WiFi 并试登录打印机，约 10~30 秒…', 'wait');
    post('/test').then(function(d){
      say((d.ok ? '&#10003; ' : '&#10007; ') + d.msg, d.ok ? 'ok' : 'bad');
    }).catch(function(){
      say('请求超时或被中断，再点一次', 'bad');
    }).then(function(){ lock(false); });
  };

  // ---- 保存 ----
  $('save').onclick = function(){
    if (!$('ssid').value.trim()){ say('先填 WiFi 名称', 'bad'); return; }
    lock(true);
    say('正在写入…', 'wait');
    post('/save').then(function(d){
      if (!d.ok){ say('&#10007; ' + d.msg, 'bad'); lock(false); return; }
      document.body.innerHTML =
        '<div class="wrap"><div class="card done"><div class="ic">&#9989;</div>' +
        '<h1>已保存</h1><div class="sub">屏幕正在重启，热点马上消失。<br>' +
        '看到温度数字就说明配好了。</div></div></div>';
    }).catch(function(){
      say('没收到回执 —— 如果屏幕已经黑了一下，说明其实保存成功了', 'bad');
      lock(false);
    });
  };
})();
</script>
</body>
</html>
)HTML";
