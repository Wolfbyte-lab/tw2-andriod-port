package com.port.witcher2.owner;
import static org.junit.Assert.*;
import java.io.File;
import java.nio.file.Files;
import org.junit.Test;
/** Tests the LocalRepairEngine.ready() decision that the launcher button and status text rely on. Does not instantiate LauncherActivity. */
public class RepairStateDecisionTest {
    private static boolean buttonWouldDisable(File local){File marker=new File(local,"repair-tables-v2/repair.sha256");return marker.isFile()&&LocalRepairEngine.ready(local);}
    private File table(File local,String markerText)throws Exception{File dir=new File(local,"repair-tables-v2");dir.mkdirs();Files.write(new File(dir,"libtw2_local_repair.so").toPath(),new byte[]{1});if(markerText!=null)Files.write(new File(dir,"repair.sha256").toPath(),markerText.getBytes("UTF-8"));return local;}
    @Test public void absentRepairIsNotReadyAndButtonRepairs()throws Exception{File local=Files.createTempDirectory("rs-absent").toFile();assertFalse(LocalRepairEngine.ready(local));assertFalse(buttonWouldDisable(local));}
    @Test public void staleV4MarkerIsNotReadyAndButtonRepairs()throws Exception{File local=table(Files.createTempDirectory("rs-stale").toFile(),"a\nb\nc\n");assertTrue(new File(local,"repair-tables-v2/repair.sha256").isFile());assertFalse(LocalRepairEngine.ready(local));assertFalse("stale marker must not turn the button into disable",buttonWouldDisable(local));}
    @Test public void currentV5MarkerIsReadyAndButtonDisables()throws Exception{File local=table(Files.createTempDirectory("rs-cur").toFile(),"a\nb\nc\n"+LocalRepairEngine.SET_ID+"\n");assertTrue(LocalRepairEngine.ready(local));assertTrue(buttonWouldDisable(local));}
}
