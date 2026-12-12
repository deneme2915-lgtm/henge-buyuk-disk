#!/bin/zsh
# macOS sanal makine hafifletme betiği
# Kullanım:  zsh hafiflet.sh            -> sadece kullanıcı ayarları (sudo gerekmez)
#            zsh hafiflet.sh --sistem   -> + sistem ayarları (Spotlight, Time Machine, güncellemeler; sudo ister)
# Geri almak için: zsh geri-al.sh

YEDEK="$HOME/.hafiflet-yedek.txt"
SISTEM=0
[[ "$1" == "--sistem" ]] && SISTEM=1

# İlk çalıştırmada eski değerleri yedekle; sonraki çalıştırmalar yedeği ezmesin
YEDEK_VAR=0
[[ -f "$YEDEK" ]] && YEDEK_VAR=1

ayarla() {  # ayarla <domain> <anahtar> <tip> <değer>
  local d="$1" k="$2" t="$3" v="$4" eski
  if [[ $YEDEK_VAR -eq 0 ]]; then
    if eski=$(defaults read "$d" "$k" 2>/dev/null); then
      print -r -- "$d|$k|$t|$eski" >> "$YEDEK"
    else
      print -r -- "$d|$k|$t|__YOK__" >> "$YEDEK"
    fi
  fi
  if defaults write "$d" "$k" "-$t" "$v" 2>/dev/null; then
    echo "  ✓ $d $k = $v"
  else
    echo "  ✗ $d $k yazılamadı (izin gerekebilir, atlandı)"
  fi
}

echo "== Animasyonlar kapatılıyor =="
ayarla NSGlobalDomain NSAutomaticWindowAnimationsEnabled bool false
ayarla NSGlobalDomain NSWindowResizeTime float 0.001
ayarla NSGlobalDomain NSScrollAnimationEnabled bool false
ayarla NSGlobalDomain NSScrollViewRubberbanding bool false
ayarla NSGlobalDomain NSToolbarFullScreenAnimationDuration float 0
ayarla NSGlobalDomain NSBrowserColumnAnimationSpeedMultiplier float 0
ayarla NSGlobalDomain NSDocumentRevisionsWindowTransformAnimation bool false
ayarla NSGlobalDomain QLPanelAnimationDuration float 0
ayarla com.apple.finder DisableAllAnimations bool true
ayarla com.apple.dock launchanim bool false
ayarla com.apple.dock mineffect string scale
ayarla com.apple.dock expose-animation-duration float 0.1
ayarla com.apple.dock autohide-time-modifier float 0
ayarla com.apple.dock autohide-delay float 0
ayarla com.apple.dock springboard-show-duration float 0
ayarla com.apple.dock springboard-hide-duration float 0
ayarla com.apple.dock springboard-page-duration float 0

echo "== Şeffaflık ve hareket azaltılıyor =="
# macOS bunları bazen korur; yazılamazsa: Sistem Ayarları > Erişilebilirlik > Ekran
ayarla com.apple.universalaccess reduceMotion bool true
ayarla com.apple.universalaccess reduceTransparency bool true

echo "== Gereksiz arka plan işleri azaltılıyor =="
ayarla com.apple.dock show-recents bool false
ayarla com.apple.dock mru-spaces bool false
ayarla com.apple.assistant.support "Assistant Enabled" bool false
ayarla com.apple.Siri StatusMenuVisible bool false
ayarla com.apple.desktopservices DSDontWriteNetworkStores bool true
ayarla com.apple.desktopservices DSDontWriteUSBStores bool true
ayarla com.apple.finder ShowRecentTags bool false
ayarla com.apple.gamed Disabled bool true
ayarla com.apple.CrashReporter DialogType string none

echo "== Dock ve Finder yeniden başlatılıyor =="
killall Dock Finder SystemUIServer 2>/dev/null

if [[ $SISTEM -eq 1 ]]; then
  echo "== Sistem ayarları (sudo şifresi istenecek) =="
  sudo -v || { echo "sudo alınamadı, sistem ayarları atlandı."; exit 1; }
  sudo mdutil -a -i off >/dev/null && echo "  ✓ Spotlight dizinleme kapatıldı"
  sudo tmutil disable 2>/dev/null && echo "  ✓ Time Machine kapatıldı"
  sudo softwareupdate --schedule off >/dev/null 2>&1 && echo "  ✓ Otomatik güncelleme kontrolü kapatıldı"
  sudo pmset -a hibernatemode 0 && echo "  ✓ Hazırda bekletme kapatıldı"
  sudo rm -f /var/vm/sleepimage 2>/dev/null
  sudo pmset -a powernap 0 2>/dev/null && echo "  ✓ Power Nap kapatıldı"
  echo "system" >> "$YEDEK.sistem"
fi

echo
echo "Bitti. Bazı ayarların tam etki etmesi için oturumu kapatıp açın."
echo "Yedek: $YEDEK  |  Geri almak için: zsh geri-al.sh"
echo
echo "== En çok kaynak kullanan 10 süreç =="
ps -Arco pid,%cpu,%mem,comm | head -11
echo
echo "== Oturum açılışında başlayan uygulamalar (elle kaldırabilirsiniz) =="
osascript -e 'tell application "System Events" to get the name of every login item' 2>/dev/null || echo "  (okunamadı)"
