$ErrorActionPreference = "Stop"

$ProjectRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$AppRoot = Join-Path $ProjectRoot "app"
$SdkRoot = $env:ANDROID_HOME
if (-not $SdkRoot) { $SdkRoot = $env:ANDROID_SDK_ROOT }
if (-not $SdkRoot) { $SdkRoot = Join-Path $env:LOCALAPPDATA "Android\Sdk" }

$CompileSdk = "35"
$MinSdk = "23"
$TargetSdk = "35"
$AndroidJar = Join-Path $SdkRoot "platforms\android-$CompileSdk\android.jar"
if (-not (Test-Path $AndroidJar)) {
    throw "Android SDK platform android-$CompileSdk bulunamadı: $AndroidJar"
}

$BuildToolsRoot = Join-Path $SdkRoot "build-tools"
$BuildTools = Get-ChildItem $BuildToolsRoot -Directory |
    Sort-Object { [version]($_.Name -replace '[^\d\.].*$', '') } -Descending |
    Select-Object -First 1 -ExpandProperty FullName
if (-not $BuildTools) {
    throw "Android build-tools bulunamadı: $BuildToolsRoot"
}

$Aapt2 = Join-Path $BuildTools "aapt2.exe"
$Aapt = Join-Path $BuildTools "aapt.exe"
$D8 = Join-Path $BuildTools "d8.bat"
$Zipalign = Join-Path $BuildTools "zipalign.exe"
$ApkSigner = Join-Path $BuildTools "apksigner.bat"

foreach ($Tool in @($Aapt2, $Aapt, $D8, $Zipalign, $ApkSigner)) {
    if (-not (Test-Path $Tool)) { throw "Gerekli araç bulunamadı: $Tool" }
}

$BuildDir = Join-Path $ProjectRoot "build\manual"
$CompiledRes = Join-Path $BuildDir "compiled-res.zip"
$GeneratedDir = Join-Path $BuildDir "generated"
$ClassesDir = Join-Path $BuildDir "classes"
$DexDir = Join-Path $BuildDir "dex"
$BuildManifest = Join-Path $BuildDir "AndroidManifest.xml"
$ClassesJar = Join-Path $BuildDir "classes.jar"
$LinkedApk = Join-Path $BuildDir "linked.apk"
$UnsignedApk = Join-Path $BuildDir "unsigned.apk"
$AlignedApk = Join-Path $BuildDir "aligned.apk"
$OutDir = Join-Path $ProjectRoot "app\build\outputs\apk\debug"
$FinalApk = Join-Path $OutDir "CaYaCar-debug.apk"

Remove-Item $BuildDir -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $GeneratedDir, $ClassesDir, $DexDir, $OutDir | Out-Null

$ManifestSource = Join-Path $AppRoot "src\main\AndroidManifest.xml"
$ManifestText = Get-Content $ManifestSource -Raw
$ManifestText = $ManifestText -replace '<manifest xmlns:android="http://schemas.android.com/apk/res/android"', '<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="com.cayadev.carcontroller" android:versionCode="1" android:versionName="1.0"'
Set-Content -Path $BuildManifest -Value $ManifestText -Encoding UTF8

& $Aapt2 compile --dir (Join-Path $AppRoot "src\main\res") -o $CompiledRes
if ($LASTEXITCODE -ne 0) { throw "aapt2 compile başarısız oldu." }

& $Aapt2 link `
    -o $LinkedApk `
    -I $AndroidJar `
    --manifest $BuildManifest `
    --java $GeneratedDir `
    --min-sdk-version $MinSdk `
    --target-sdk-version $TargetSdk `
    $CompiledRes
if ($LASTEXITCODE -ne 0) { throw "aapt2 link başarısız oldu." }

$JavaFiles = @()
$JavaFiles += Get-ChildItem (Join-Path $AppRoot "src\main\java") -Recurse -Filter *.java | ForEach-Object { $_.FullName }
$JavaFiles += Get-ChildItem $GeneratedDir -Recurse -Filter *.java | ForEach-Object { $_.FullName }
if ($JavaFiles.Count -eq 0) { throw "Derlenecek Java dosyası bulunamadı." }

& javac -encoding UTF-8 -Xlint:-options -source 8 -target 8 -bootclasspath $AndroidJar -d $ClassesDir $JavaFiles
if ($LASTEXITCODE -ne 0) { throw "javac başarısız oldu." }

& jar cf $ClassesJar -C $ClassesDir .
if ($LASTEXITCODE -ne 0) { throw "classes.jar oluşturulamadı." }

& $D8 --min-api $MinSdk --lib $AndroidJar --output $DexDir $ClassesJar
if ($LASTEXITCODE -ne 0) { throw "d8 başarısız oldu." }

Copy-Item $LinkedApk $UnsignedApk -Force
Push-Location $DexDir
try {
    & $Aapt add $UnsignedApk "classes.dex"
    if ($LASTEXITCODE -ne 0) { throw "classes.dex APK'ye eklenemedi." }
} finally {
    Pop-Location
}

& $Zipalign -f -p 4 $UnsignedApk $AlignedApk
if ($LASTEXITCODE -ne 0) { throw "zipalign başarısız oldu." }

# Keystore'u silinmeyen kalıcı bir konumda tut (BuildDir her derlemede temizleniyor).
$AndroidHome = Join-Path $ProjectRoot "build\keystore"
$DebugKeystore = Join-Path $AndroidHome "debug.keystore"
if (-not (Test-Path $DebugKeystore)) {
    New-Item -ItemType Directory -Force $AndroidHome | Out-Null
    # keytool ilerleme mesajlarını stderr'e yazar; bu PowerShell ortamında
    # ($ErrorActionPreference = Stop ile) doğrudan çağrı script'i kilitler.
    # Start-Process stderr'i PowerShell hata akışına sokmadan çalıştırır.
    $keytoolArgs = @(
        "-genkeypair",
        "-keystore", $DebugKeystore,
        "-storepass", "android",
        "-keypass", "android",
        "-alias", "androiddebugkey",
        "-keyalg", "RSA",
        "-keysize", "2048",
        "-validity", "10000",
        "-dname", '"CN=Android Debug,O=Android,C=US"'
    )
    Start-Process -FilePath "keytool" -ArgumentList $keytoolArgs -NoNewWindow -Wait
    if (-not (Test-Path $DebugKeystore)) { throw "Debug imza anahtarı oluşturulamadı." }
}

& $ApkSigner sign `
    --ks $DebugKeystore `
    --ks-pass pass:android `
    --key-pass pass:android `
    --out $FinalApk `
    $AlignedApk
if ($LASTEXITCODE -ne 0) { throw "APK imzalama başarısız oldu." }

& $ApkSigner verify --verbose $FinalApk
if ($LASTEXITCODE -ne 0) { throw "APK doğrulama başarısız oldu." }

Write-Host "APK hazır: $FinalApk"
