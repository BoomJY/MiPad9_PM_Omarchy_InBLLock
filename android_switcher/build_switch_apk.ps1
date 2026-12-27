param(
  [Parameter(Mandatory=$true)][string]$SdkToolsDir,
  [Parameter(Mandatory=$true)][string]$JdkBin,
  [Parameter(Mandatory=$true)][string]$Keystore,
  [string]$KeyAlias = "omarchy",
  [string]$KeystorePass = $env:KS_PASS
)
$ErrorActionPreference = "Stop"
if (-not $KeystorePass) {
  throw "Set -KeystorePass or env:KS_PASS (generate a debug keystore via keytool -genkeypair first)."
}

$ROOT = Split-Path -Parent $MyInvocation.MyCommand.Path
$SRC  = "$ROOT\src"
$BLD  = "$ROOT\build"
$BT   = "$SdkToolsDir\bt30"
$AJAR = "$SdkToolsDir\android.jar"
$FINAL = "$ROOT\OmarchySwitch.apk"

if (Test-Path $BLD) { Remove-Item -Recurse -Force $BLD }
New-Item -ItemType Directory -Force -Path "$BLD\gen","$BLD\classes","$BLD\dex" | Out-Null

& "$BT\aapt2.exe" compile --dir "$SRC\res" -o "$BLD\res.zip"
if ($LASTEXITCODE -ne 0) { throw "aapt2 compile failed" }

& "$BT\aapt2.exe" link -I $AJAR --manifest "$SRC\AndroidManifest.xml" --java "$BLD\gen" --min-sdk-version 31 --target-sdk-version 34 --auto-add-overlay -o "$BLD\unsigned.apk" "$BLD\res.zip"
if ($LASTEXITCODE -ne 0) { throw "aapt2 link failed" }

& "$JdkBin\javac.exe" -encoding UTF-8 -source 1.8 -target 1.8 -classpath $AJAR -d "$BLD\classes" "$BLD\gen\com\o3lab\switcher\R.java" "$SRC\java\com\o3lab\switcher\MainActivity.java"
if ($LASTEXITCODE -ne 0) { throw "javac failed" }

$classes = Get-ChildItem -Path "$BLD\classes" -Recurse -Filter "*.class" | ForEach-Object { $_.FullName }
& "$JdkBin\java.exe" -cp "$BT\lib\d8.jar" com.android.tools.r8.D8 --release --min-api 31 --lib $AJAR --output "$BLD\dex" @classes
if ($LASTEXITCODE -ne 0) { throw "d8 failed" }

python -c "import zipfile; z=zipfile.ZipFile(r'$BLD\unsigned.apk','a'); z.write(r'$BLD\dex\classes.dex','classes.dex',zipfile.ZIP_DEFLATED); z.close()"
if ($LASTEXITCODE -ne 0) { throw "pack failed" }

& "$BT\zipalign.exe" -f -p 4 "$BLD\unsigned.apk" "$BLD\aligned.apk"
& "$JdkBin\java.exe" -jar "$BT\lib\apksigner.jar" sign --ks $Keystore --ks-key-alias $KeyAlias --ks-pass "pass:$KeystorePass" --key-pass "pass:$KeystorePass" --out $FINAL "$BLD\aligned.apk"
& "$JdkBin\java.exe" -jar "$BT\lib\apksigner.jar" verify $FINAL
Get-Item $FINAL | Select-Object FullName,Length
