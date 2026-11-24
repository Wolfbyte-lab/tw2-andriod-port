package com.port.witcher2.owner;
import java.io.*;import java.nio.file.*;import java.util.concurrent.atomic.AtomicBoolean;import java.util.zip.*;
public final class LocalKitInstallerTest {
 static byte[] zip(String[] names)throws Exception{ByteArrayOutputStream b=new ByteArrayOutputStream();try(ZipOutputStream z=new ZipOutputStream(b)){for(String name:names){z.putNextEntry(new ZipEntry(name));z.write("test".getBytes());z.closeEntry();}}return b.toByteArray();}
 static void check(boolean x)throws Exception{if(!x)throw new Exception("assertion failed");}
 public static void main(String[] args)throws Exception{
  File root=Files.createTempDirectory("kit-tests").toFile(),dest=new File(root,"kit");
  try{LocalKitInstaller.install(new ByteArrayInputStream(zip(new String[]{"../escape"})),dest,new AtomicBoolean());throw new Exception("zip slip accepted");}catch(IOException expected){}check(!new File(root,"escape").exists());check(!new File(root,"compiler-kit-incomplete").exists());
  try{LocalKitInstaller.install(new ByteArrayInputStream(zip(new String[]{"only-one"})),dest,new AtomicBoolean());throw new Exception("partial kit accepted");}catch(IOException expected){}check(!dest.exists());
  LocalKitInstaller.install(new ByteArrayInputStream(zip(new String[]{"kit-files.json","plugin/plugin_shim.cpp"})),dest,new AtomicBoolean());check(new File(dest,"plugin/plugin_shim.cpp").isFile());
  try{LocalKitInstaller.install(new ByteArrayInputStream(new byte[0]),dest,new AtomicBoolean());throw new Exception("existing kit overwritten");}catch(IOException expected){}check(dest.exists());
  System.out.println("PASS: kit path traversal blocked, incomplete staging cleaned, required entries checked, existing kit preserved");
 }
}
