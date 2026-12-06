rem Install the NDK package for your development platform
rem https://developer.android.com/ndk/downloads
rem Add the NDK path to the system path

rem Intermediate objects go to %TEMP%\libs\swe-android-lib\obj (RAM disk), not to obj\ here;
rem the .so files still land in libs\. Forward slashes: make takes them better than backslashes.
rem Extra arguments are passed on, e.g. build.cmd NDK_LIBS_OUT=... or build.cmd clean
setlocal
set "NDK_OBJ=%TEMP:\=/%/libs/swe-android-lib/obj"
ndk-build V=1 NDK_OUT=%NDK_OBJ% %*