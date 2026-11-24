# Pure Java import checks

Compile ImportChecksTest.java here together with
real-runtime/android/com/port/witcher2/owner/ImportChecks.java and run
com.port.witcher2.owner.ImportChecksTest. Uses synthetic bytes only, no game data.
Checks a standard SHA256 fixture, unsafe/reserved filenames, null stream,
cancellation before a read, thread interruption and propagation of read failures.
Not an Android Storage Access Framework, Activity lifecycle or real-game test.
