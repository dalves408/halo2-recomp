#!/bin/bash
# build_apk.sh: the app's APK without Gradle (WSL): SDL2's Java + MainActivity, libmain.so from the CMake build
# (android/CMakeLists.txt with -DH2_APP=ON), signed with a local debug key. Output: /root/h2a/apk/halo2.apk
set -e
SDK=${ANDROID_SDK:-/opt/android-sdk}
BT=$SDK/build-tools/34.0.0
JAR=$SDK/platforms/android-34/android.jar
SDL=${SDL_SRC:-/root/h2a/SDL2-2.30.9}
APP=$(cd "$(dirname "$0")" && pwd)
LIB=${LIBMAIN:-/root/h2a/build/libmain.so}
O=/root/h2a/apk
NDKBIN=/opt/android-ndk-r27c/toolchains/llvm/prebuilt/linux-x86_64/bin
rm -rf $O/halo2.apk $O/stage $O/classes $O/gen; mkdir -p $O/stage/lib/arm64-v8a $O/classes $O/gen

$BT/aapt2 compile --dir $APP/res -o $O/res.zip
# H2_DEBUGGABLE=1: a test build (run-as, profilers); a release never is
$BT/aapt2 link ${H2_DEBUGGABLE:+--debug-mode} -I $JAR --manifest $APP/AndroidManifest.xml -o $O/base.apk --java $O/gen $O/res.zip --auto-add-overlay
# the JDK's own java.* (lambdas need its LambdaMetafactory), android.* from the platform jar; d8 desugars
javac -nowarn --release 11 -cp $JAR -d $O/classes \
    $(find $SDL/android-project/app/src/main/java -name '*.java') $(find $APP/java $O/gen -name '*.java') 2> $O/javac.log \
    || { grep -v "^Note:" $O/javac.log; exit 1; }
$BT/d8 --release --min-api 30 --lib $JAR --output $O/stage $(find $O/classes -name '*.class')
$NDKBIN/llvm-strip --strip-debug -o $O/stage/lib/arm64-v8a/libmain.so $LIB
# the first-run setup's importers (SetupActivity, app_setup.c), built beside libmain.so
$NDKBIN/llvm-strip --strip-debug -o $O/stage/lib/arm64-v8a/libh2setup.so $(dirname $LIB)/libh2setup.so

python3 - "$O" "$APP/build_apk.sh" <<'PY'
import sys, zipfile, shutil, os
o = sys.argv[1]
shutil.copy(f"{o}/base.apk", f"{o}/unsigned.apk")
with zipfile.ZipFile(f"{o}/unsigned.apk", "a", zipfile.ZIP_DEFLATED) as z:
    z.write(f"{o}/stage/classes.dex", "classes.dex")
    z.write(f"{o}/stage/lib/arm64-v8a/libmain.so", "lib/arm64-v8a/libmain.so")
    z.write(f"{o}/stage/lib/arm64-v8a/libh2setup.so", "lib/arm64-v8a/libh2setup.so")
    # the starter list of combiner shaders the app builds at launch (copied beside the game files, app_android.c)
    # Android's own list (android/shader_keys_android.bin, recorded on Android: its keys carry the reversed depth
    # and the no-geometry-shader lighting bits, which the Windows list's do not), else the Windows one
    here = os.path.dirname(os.path.abspath(sys.argv[2]))
    keys = os.path.join(here, "../shader_keys_android.bin")
    if not os.path.exists(keys):
        keys = os.path.join(here, "../../installer/shader_keys.bin")
    if os.path.exists(keys):
        z.write(keys, "assets/apk_shader_keys.bin")   # app_android.c: "apk_" + the name it is copied to
    # compiled vertex shaders recorded on Android (scripts/android_shaders.py), unpacked into the cache at launch
    # the bots' starter memory: unpacked beside the game files at launch (app_android.c), found there by h2_bot.c
    bots = os.path.join(here, "../../installer/bot_starter")
    names = sorted(n for n in os.listdir(bots) if n.endswith(".txt"))
    z.writestr("assets/apk_bot_starter/list.txt", "".join(n + "\n" for n in names))
    for n in names:
        z.write(os.path.join(bots, n), "assets/apk_bot_starter/" + n)
    # title update 1.5 made from the player's disc (halo2_import's patches/, unpacked by SetupActivity)
    # (git-ignored: H2_PATCHES, else this tree's installer/patches, else the Windows work tree's)
    import glob
    h2ps = []
    for d in (os.environ.get("H2_PATCHES", ""), os.path.join(here, "../../installer/patches"),
              "/mnt/c/Recomp/Halo2-Insig/halo2-native-tu15/installer/patches"):
        h2ps = sorted(glob.glob(os.path.join(d, "*.tu15.h2p"))) if d else []
        if h2ps: break
    if len(h2ps) < 2:
        sys.exit("build_apk.sh: the title update patches (*.tu15.h2p) were not found: set H2_PATCHES")
    for h2p in h2ps:
        z.write(h2p, "assets/patches/" + os.path.basename(h2p))
    pack = os.path.join(here, "../shader_vs_pack.bin")
    if os.path.exists(pack):
        z.write(pack, "assets/apk_shader_vs_pack.bin")
    # the pipelines met in play (data/shader-cache/vk_pipes.bin of test devices, scripts/merge_vk_pipes.py)
    pipes = os.path.join(here, "../vk_pipes_pack.bin")
    if os.path.exists(pipes):
        z.write(pipes, "assets/apk_vk_pipes_pack.bin")
PY
$BT/zipalign -p -f 4 $O/unsigned.apk $O/aligned.apk
[ -f /root/h2a/debug.keystore ] || keytool -genkeypair -keystore /root/h2a/debug.keystore -storepass android \
    -keypass android -alias h2debug -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Halo 2 Recomp debug" >/dev/null 2>&1
$BT/apksigner sign --ks /root/h2a/debug.keystore --ks-pass pass:android --ks-key-alias h2debug \
    --out $O/halo2.apk $O/aligned.apk
ls -la $O/halo2.apk
