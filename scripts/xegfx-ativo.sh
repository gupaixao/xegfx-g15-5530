#!/bin/bash
# Ativa o XeGfx (aceleração e área de trabalho na GPU Intel) em TODO boot. Fica ativo até alguém reverter.
# Proteção: "ativando" que sobrou = o boot anterior travou antes de confirmar; nenhum quadro na tela = tela
# congelada. Nos dois casos volta ao ponto salvo (driver da Apple) e reinicia.
# Reverter à mão: entrada "G15: Reverter ao ponto salvo" no OpenCore, ou: sudo /Library/G15Restore/xegfx/teste.sh reverter
B=/Library/G15Restore; S=$B/xegfx; G=/Library/GPUBundles
R="$S/resultado/$(date +%Y%m%d-%H%M%S)-ativo"; mkdir -p "$R"; chmod -R a+rX "$S/resultado"
diz() { echo "$(date '+%F %T') $*" >> "$R/ativo.log"; sync; }
tira_plugin() {
  rm -rf $G/NVMTLDriverXe.bundle $G/nvmtl-xe $G/nvmtl-xe-allow.txt
  nvram -d 7C436110-AB2A-4BBB-A880-FE41995C9F82:xeintelfb-starts 2>/dev/null
  nvram -d xegfx-boot-starts 2>/dev/null
}
voltar() {
  diz "voltando ao driver da Apple: $1"
  dmesg > "$R/dmesg.txt" 2>&1
  sysctl -b debug.xegfx_log > "$R/log-driver.txt" 2>/dev/null
  sysctl -a 2>/dev/null | grep -E '^debug\.(nvaccel|nmxaccel|xegfx)' | grep -v xegfx_log > "$R/sysctl.txt"
  cp /private/tmp/nvmtl*.log "$R/" 2>/dev/null
  log show --last 3m --style compact --predicate 'process == "WindowServer"' 2>/dev/null | tail -4000 > "$R/log-windowserver.txt"
  tira_plugin
  rm -f "$S/armado" "$S/rodando" "$S/ativando"
  bash "$B/restaurar.sh" >> "$R/ativo.log" 2>&1
  chmod -R a+rX "$S/resultado"; sync
  shutdown -r now
  exit 0
}
[ "${1:-}" = reverter ] && voltar "pedido manual"

rm -f "$S/armado"
# XeGfx fora (o resgate já rodou): só limpa o que sobrou do plugin
[ -d /Library/Extensions/XeGfx.kext ] || { diz "XeGfx não está instalado"; tira_plugin; rm -f "$S/ativando"; exit 0; }
[ -f "$S/ativando" ] && voltar "o boot anterior travou antes de confirmar"

# resgate pedido neste boot? A variável ainda existe, ou o restaurar.sh já escreveu o log (ele grava o log ANTES
# de apagar a variável, então nesta ordem não há corrida)
BOOT=$(sysctl -n kern.boottime | sed -E 's/.*sec = ([0-9]+),.*/\1/')
if nvram g15restaurar >/dev/null 2>&1 || { [ -f "$B/restaurar.log" ] && [ "$(stat -f %m "$B/restaurar.log")" -gt "$BOOT" ]; }; then
  diz "resgate pedido neste boot; não ativa"; exit 0
fi
# espera uma condição ficar verdadeira (a cada 0,2 s, até $1 segundos), em vez de dormir um tempo fixo
ate() { local fim=$((SECONDS + $1)); shift; until eval "$*" >/dev/null 2>&1; do [ $SECONDS -ge $fim ] && return 1; sleep 0.2; done; }
# Com login automático o WindowServer morre no meio do login. O loginwindow normalmente sai em 1 s e o launchd cria
# outro; quando ele fica preso, o novo WindowServer espera por ele para sempre (tela preta, 10/12 16:56).
reinicia_windowserver() {
  local lw=$(pgrep -x loginwindow | head -1)
  killall -9 WindowServer
  if [ -n "$lw" ] && ! ate 8 "! kill -0 $lw"; then
    diz "loginwindow $lw não saiu com o WindowServer; encerrando"
    kill -9 "$lw"
  fi
}
tem_fb() { ioreg -l -w0 -r -c IONDRVFramebuffer | grep "$1" >/dev/null; }
kmutil showloaded 2>/dev/null > "$R/kexts-antes.txt"
grep -q 'AppleIntelTGLGraphics' "$R/kexts-antes.txt" && voltar "driver da Apple carregado"
touch "$S/ativando"; sync
# a guarda de boot do NullMoth conta mortes do WindowServer contra o driver NVIDIA; com o XeGfx ela fica parada
launchctl bootout system/com.nullmoth.bootguard 2>/dev/null
( sleep 300; [ -f "$S/ativando" ] && voltar "ativação não terminou em 5 min" ) &
PRAZO=$!

# Boot nativo (boot-arg xegfxboot=1): o próprio kext casa com a GPU, faz os estágios e arma a tela; o WindowServer
# espera por ela dentro do plugin. Aqui só se vigia. Se a guarda da NVRAM recusou o boot nativo, o serviço XeGfxBoot
# não existe e segue o caminho manual.
echo '!*' > $G/nvmtl-xe-allow.txt; chmod 644 $G/nvmtl-xe-allow.txt
NATIVO=
ate 5 "ioreg -r -c XeGfxBoot -d1 | grep XeGfxBoot" && NATIVO=1
if [ -n "$NATIVO" ]; then
  ate 90 "ioreg -r -c XeGfxBoot -d1 | grep XeGfxBootTimes" || voltar "o boot nativo não terminou"
  diz "boot nativo: $(ioreg -r -c XeGfxBoot -d1 | sed -n 's/.*"XeGfxBootTimes" = "\(.*\)"/\1/p'); WindowServer $(pgrep -x WindowServer)"
  ioreg -r -c XeGfxBoot -d1 | grep 'stages 7 .*armed 1' >/dev/null || voltar "o boot nativo falhou"
  if ! ate 25 '[ $(sysctl -n debug.nvaccel_iop_ok) -ge 60 ]'; then
    diz "NATIVO SEM QUADROS ($(sysctl -n debug.nvaccel_iop_ok)): reiniciando o WindowServer"
    reinicia_windowserver
  fi
else
kmutil load -b org.watchthelight.XeGfx >> "$R/ativo.log" 2>&1
ate 30 'sysctl -n debug.xegfx_stage' || voltar "XeGfx não carregou"
for n in 1 2 3 4 5 6; do
  sysctl debug.xegfx_stage=$n >> "$R/ativo.log" 2>&1
  ate 30 "[ \$(sysctl -n debug.xegfx_stage) -ge $n ]" || voltar "estágio $n falhou"
done
kmutil load -b org.watchthelight.XeGfxAccel >> "$R/ativo.log" 2>&1
sysctl debug.xegfx_stage=7 >> "$R/ativo.log" 2>&1
ate 30 '[ $(sysctl -n debug.xegfx_stage) -ge 7 ]' || voltar "estágio 7 falhou"
ate 30 "tem_fb 'class XeGfxIntelFramebuffer'" || voltar "framebuffer do XeGfx não assumiu a tela"
diz "estágios 1-7 ok"
# o framebuffer lê o EDID do painel pelo AUX; sem isso a tela congelaria, então desiste antes de tocar nela
ate 15 "tem_fb '\"NVRMTiming\"'" || voltar "painel não detectado pelo EDID"
diz "painel detectado: $(dmesg | grep -E 'XeGfxIntelFB: (EDID|timing|refresh)' | sed 's/.*XeGfxIntelFB: //' | tr '\n' ';')"

# '!*' = qualquer processo recebe o Metal, depois de debug.nvaccelfb=1
echo '!*' > $G/nvmtl-xe-allow.txt; chmod 644 $G/nvmtl-xe-allow.txt
kmutil load -b org.watchthelight.XeGfxAGDC >> "$R/ativo.log" 2>&1
# K5: sem a resposta de link (0x921) o CoreDisplay fica sem as capacidades do painel e não manda quadros
ate 15 'sysctl debug.xegfx_agdc_k5=1' || voltar "AGDC não registrou o K5"
ate 15 'sysctl debug.xegfx_agdc=1 && [ $(sysctl -n debug.xegfx_agdc) = 1 ]' || voltar "AGDC não subiu"
# iop=1: o WindowServer entrega os quadros ao acelerador, que copia para o painel
# nvaccelfb=3: registra a tela COM o recurso de scanout; no nível 1 o pipe fica inativo e a tela congela
ate 30 'ioreg -c NMXAccel -r -d1 | grep NMXAccel && sysctl -n debug.nvaccelfb' || voltar "o acelerador não apareceu"
sleep 2
sysctl debug.nvaccel_iop=1 >> "$R/ativo.log" 2>&1
sysctl debug.nvaccelfb=3 >> "$R/ativo.log" 2>&1
ate 30 '[ $(sysctl -n debug.nvaccelfb) = 1 ]' || voltar "o acelerador não assumiu a tela"
sleep 1
diz "reiniciando o WindowServer ($(( $(date +%s) - BOOT )) s após o boot)"
reinicia_windowserver
fi

quadros=0
for i in $(seq 1 12); do
  sleep 5
  quadros=$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo 0)
  diz "t=$((i*5))s quadros=$quadros falhas=$(sysctl -n debug.nvaccel_iop_fail) windowserver=$(pgrep -x WindowServer)"
  dmesg > "$R/dmesg.txt"
  [ "$quadros" -gt 0 ] && break
done
[ "$quadros" -gt 0 ] || voltar "nenhum quadro chegou à tela em 60 s"

# confirma depois de 3 min com quadros andando e sem hang no driver
for i in $(seq 1 12); do
  sleep 15
  q=$(sysctl -n debug.nvaccel_iop_ok)
  ruim=$(sysctl -b debug.xegfx_log 2>/dev/null | grep -aciE 'GPU HANG|wedged|resetting')
  diz "confirmando $((i*15))s quadros=$q hang_no_driver=$ruim windowserver=$(pgrep -x WindowServer)"
  sysctl -b debug.xegfx_log > "$R/log-driver.txt" 2>/dev/null
  dmesg > "$R/dmesg.txt"
  [ "$ruim" -gt 0 ] && voltar "hang no driver"
  # um boot bom passa de 500 quadros em 30 s; poucos quadros = tela parada
  [ "$i" -ge 3 ] && [ "$q" -lt 60 ] && voltar "tela parada ($q quadros)"
done
rm -f "$S/ativando"
[ -n "$NATIVO" ] && nvram -d xegfx-boot-starts
sync
kill $PRAZO 2>/dev/null
sysctl -a 2>/dev/null | grep -E '^debug\.(nvaccel|nmxaccel|xegfx_agdc)' > "$R/sysctl.txt"
chmod -R a+rX "$S/resultado"
diz "CONFIRMADO: XeGfx ativo"
