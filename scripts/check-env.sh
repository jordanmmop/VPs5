#!/usr/bin/env bash
# Analyse de l'environnement Linux (equivalent de check-env.ps1). N'installe rien.
set -u
missing=()
show() { printf '%-22s %s\n' "$1" "$2"; }

show "Systeme" "$(. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME") ($(uname -sr))"
show "Processeur" "$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs) - $(nproc) threads"
show "Memoire" "$(free -h | awk '/Mem:/ {print $2 " au total, " $7 " disponibles"}')"
for t in g++ clang++ cmake ninja git; do
  if command -v "$t" >/dev/null; then show "$t" "$($t --version | head -1)"; else show "$t" "absent"; fi
done
command -v g++ >/dev/null || command -v clang++ >/dev/null || missing+=("compilateur C++20")
command -v cmake >/dev/null || missing+=("cmake>=3.21")
if pkg-config --exists Qt6Widgets 2>/dev/null || [ -f /usr/lib/x86_64-linux-gnu/cmake/Qt6/Qt6Config.cmake ]; then
  show "Qt 6" "$(pkg-config --modversion Qt6Widgets 2>/dev/null || echo present)"
else
  show "Qt 6" "absent (paquet qt6-base-dev) - seuls le CLI et les tests seront compilables (-DPS5V_BUILD_GUI=OFF)"
fi
if ldconfig -p 2>/dev/null | grep -q libvulkan.so.1; then show "Chargeur Vulkan" "present"; else show "Chargeur Vulkan" "absent (libvulkan1)"; fi
if command -v vulkaninfo >/dev/null; then vulkaninfo --summary 2>/dev/null | grep -E 'deviceName|apiVersion' | head -4 | sed 's/^/  /'; fi
if [ ${#missing[@]} -gt 0 ]; then echo "Prerequis manquants : ${missing[*]}"; exit 1; fi
echo "Prerequis obligatoires presents."
