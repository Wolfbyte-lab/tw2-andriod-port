"""Static wiring checks, not native execution or Android device evidence."""
from pathlib import Path
import re
import unittest
ROOT=Path(__file__).resolve().parents[1]
class RuntimeContract(unittest.TestCase):
    def test_native_touch_signatures_match_java(self):
        java=(ROOT/'real-runtime/android/com/port/witcher2/owner/GameActivity.java').read_text()
        cpp=(ROOT/'real-runtime/main.cpp').read_text()
        for name,return_type in [('nativeOpenTouchDevice','jboolean'),('nativeCloseTouchDevice','void')]:
            self.assertRegex(java,r'private static native (?:boolean|void) '+name+r'\(\)')
            self.assertRegex(cpp,r'JNIEXPORT '+return_type+r' JNICALL\s+Java_com_port_witcher2_owner_GameActivity_'+name+r'\(JNIEnv\*, jclass\)')
        self.assertIn('GetMethodID(cls, "onNativeInputReady", "()V")',cpp)
        self.assertIn('public void onNativeInputReady()',java)
        self.assertIn('controls.setEnabled(nativeOpenTouchDevice())',java)
    def test_no_fake_gameplay_boundary(self):
        cpp=(ROOT/'real-runtime/main.cpp').read_text()
        self.assertIn('guest thread created suspended, execution not yet observed',cpp)
        self.assertIn('XEX loaded, guest thread not started',cpp)
        self.assertNotIn('gameplay success',cpp.lower())
    def test_preflight_before_staging_or_copy(self):
        java=(ROOT/'real-runtime/android/com/port/witcher2/owner/LauncherActivity.java').read_text()
        self.assertLess(java.index('verifySourceXex(tree, document);'),java.index('if (!staging.mkdirs())'))
        self.assertLess(java.index('if (!staging.mkdirs())'),java.index('copyFolder(tree, document, staging, 0);'))
        self.assertIn('if (!ImportChecks.EXACT_HASH.equals(hash))',java)
if __name__=='__main__':unittest.main()
