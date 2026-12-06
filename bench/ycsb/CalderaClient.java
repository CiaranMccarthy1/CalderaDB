package caldera;

import java.io.*;
import java.net.*;
import java.util.*;
import site.ycsb.*;

public final class CalderaClient extends DB {
  private static final java.util.regex.Pattern KEY = java.util.regex.Pattern.compile("[A-Za-z0-9_-]+");
  private Socket socket;
  private DataInputStream in;
  private DataOutputStream out;

  public void init() throws DBException {
    if (!"1".equals(getProperties().getProperty("fieldcount")))
      throw new DBException("Caldera binding requires fieldcount=1");
    try {
      socket = new Socket();
      socket.connect(new InetSocketAddress("127.0.0.1",
          Integer.parseInt(getProperties().getProperty("caldera.port"))), 10000);
      socket.setTcpNoDelay(true);
      socket.setSoTimeout(10000);
      in = new DataInputStream(new BufferedInputStream(socket.getInputStream()));
      out = new DataOutputStream(new BufferedOutputStream(socket.getOutputStream()));
    } catch (IOException e) { throw new DBException(e); }
  }

  public void cleanup() throws DBException {
    try { socket.close(); } catch (IOException e) { throw new DBException(e); }
  }

  private String id(String table, String key) {
    if (!"usertable".equals(table) || !KEY.matcher(key).matches())
      throw new IllegalArgumentException("Unsupported table or key");
    return key;
  }

  private String reply() throws IOException {
    out.flush();
    String line = in.readLine();
    if (line == null) throw new EOFException();
    return line;
  }

  private Status status(String line) {
    if ("+OK".equals(line)) return Status.OK;
    return "-NOT_FOUND".equals(line) ? Status.NOT_FOUND : Status.ERROR;
  }

  public Status read(String t, String k, Set<String> fields, Map<String,ByteIterator> result) {
    if (fields != null && !fields.equals(Collections.singleton("field0"))) return Status.ERROR;
    try {
      out.writeBytes("BGET " + id(t,k) + "\n");
      String header = reply();
      if (!header.startsWith("$")) return "-NOT_FOUND".equals(header) ? Status.NOT_FOUND : Status.ERROR;
      int size = Integer.parseInt(header.substring(1));
      if (size < 0 || size > 1048576) throw new IOException("Invalid value length");
      byte[] value = new byte[size];
      in.readFully(value);
      result.put("field0", new ByteArrayByteIterator(value));
      return Status.OK;
    } catch (IOException e) { throw new UncheckedIOException(e); }
  }

  public Status insert(String t, String k, Map<String,ByteIterator> values) {
    if (!values.keySet().equals(Collections.singleton("field0"))) return Status.ERROR;
    byte[] value = values.get("field0").toArray();
    try {
      out.writeBytes("BSET " + id(t,k) + " " + value.length + "\n");
      out.write(value);
      return status(reply());
    } catch (IOException e) { throw new UncheckedIOException(e); }
  }

  public Status update(String t,String k,Map<String,ByteIterator> v) { return insert(t,k,v); }

  public Status delete(String t,String k) {
    try {
      out.writeBytes("DEL " + id(t,k) + "\n");
      return status(reply());
    } catch (IOException e) { throw new UncheckedIOException(e); }
  }

  public Status scan(String t,String k,int count,Set<String> fields,Vector<HashMap<String,ByteIterator>> rows) {
    return Status.NOT_IMPLEMENTED;
  }

  public static void main(String[] args) throws Exception {
    CalderaClient db = new CalderaClient();
    Properties p = new Properties();
    p.setProperty("fieldcount","1");
    p.setProperty("caldera.port",args[0]);
    db.setProperties(p);
    db.init();
    try {
      Map<String,ByteIterator> row = new HashMap<>();
      for (byte[] bytes : new byte[][]{{0,13,10}, {42,0}}) {
        row.put("field0",new ByteArrayByteIterator(bytes));
        if (db.insert("usertable","probe",row) != Status.OK ||
            db.read("usertable","probe",null,row) != Status.OK ||
            !Arrays.equals(bytes,row.get("field0").toArray())) throw new AssertionError("round trip");
      }
      if (db.delete("usertable","probe") != Status.OK ||
          db.read("usertable","probe",null,row) != Status.NOT_FOUND) throw new AssertionError("delete");
    } finally { db.cleanup(); }
  }
}
