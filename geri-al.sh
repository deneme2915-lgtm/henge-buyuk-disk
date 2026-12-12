#!/bin/zsh
# hafiflet.sh ile yapılan değişiklikleri geri alır.
YEDEK="$HOME/.hafiflet-yedek.txt"
[[ -f "$YEDEK" ]] || { echo "Yedek bulunamadı: $YEDEK"; exit 1; }

echo "== Kullanıcı ayarları geri yükleniyor =="
while IFS='|' read -r d k t v; do
  if [[ "$v" == "__YOK__" ]]; then
    defaults delete "$d" "$k" 2>/dev/null && echo "  ✓ $d $k silindi (varsayılana döndü)"
  else
    defaults write "$d" "$k" "-$t" "$v" 2>/dev/null && echo "  ✓ $d $k = $v"
  fi
done < "$YEDEK"
killall Dock Finder SystemUIServer 2>/dev/null

if [[ -f "$YEDEK.sistem" ]]; then
  echo "== Sistem ayarları geri yükleniyor (sudo şifresi istenecek) =="
  sudo -v && {
    sudo mdutil -a -i on >/dev/null && echo "  ✓ Spotlight dizinleme açıldı"
    sudo tmutil enable 2>/dev/null && echo "  ✓ Time Machine açıldı"
    sudo softwareupdate --schedule on >/dev/null 2>&1 && echo "  ✓ Otomatik güncelleme açıldı"
    sudo pmset -a hibernatemode 3 && echo "  ✓ Hazırda bekletme varsayılana döndü"
    sudo pmset -a powernap 1 2>/dev/null
    rm -f "$YEDEK.sistem"
  }
fi

rm -f "$YEDEK"
echo "Bitti. Oturumu kapatıp açmanız önerilir."
