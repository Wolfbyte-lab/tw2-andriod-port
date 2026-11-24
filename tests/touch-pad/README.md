# Isolated Java touch-pad state test

Compile the two files under org/libsdl/app here together with only
real-runtime/android/org/libsdl/app/Tw2TouchPad.java, then run
org.libsdl.app.TouchTest. The stub SDLControllerManager captures calls instead
of using JNI. Do not include this stub in an APK.

Checks single virtual-device registration, neutral triggers at-1, clamped stick
axes, trigger press and complete reset. Does not validate SDL native registration,
Android multi-touch events, device assignment, guest input or visual layout.
