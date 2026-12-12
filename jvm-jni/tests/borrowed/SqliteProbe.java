package probe.borrowed;

import java.sql.Connection;
import java.sql.Driver;
import java.sql.DriverManager;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.Arrays;
import java.util.Enumeration;
import org.sqlite.Function;

/** Loaded with the original JDBC driver so it can release its own registrations. */
public final class SqliteProbe {
  private static final int[] SIZES = {1, 1024, 1025, 4096, 16384, 16385, 1048576};

  private static byte[] bytes(int size) {
    byte[] data = new byte[size];
    for (int i = 0; i < size; i++) data[i] = (byte) (size + i * 17);
    return data;
  }

  private static final class Echo extends Function {
    int calls;

    @Override
    protected void xFunc() throws SQLException {
      byte[] value = value_blob(0);
      if (++calls == 3) System.gc();
      result(value);
    }
  }

  private static void exercise(Connection db) throws SQLException {
    Echo echo = new Echo();
    Function.create(db, "guest_echo", echo);
    try (Statement statement = db.createStatement()) {
      statement.execute("CREATE TABLE sample(id INTEGER PRIMARY KEY, payload BLOB, label TEXT)");
      db.setAutoCommit(false);
      try (PreparedStatement insert = db.prepareStatement("INSERT INTO sample VALUES (?, ?, ?)")) {
        for (int id = 0; id < SIZES.length; ++id) {
          insert.setInt(1, id);
          insert.setBytes(2, bytes(SIZES[id]));
          insert.setString(3, "数据-" + id);
          if (insert.executeUpdate() != 1) throw new AssertionError(id);
        }
      }
      db.commit();
      statement.executeUpdate("DELETE FROM sample WHERE id = 0");
      try {
        statement.executeUpdate("INSERT INTO sample(id) VALUES (1)");
        throw new AssertionError("Expected a duplicate key");
      } catch (SQLException expected) {
        if (expected.getErrorCode() != 19) throw expected;
      }
      db.rollback();
      try (ResultSet rows =
               statement.executeQuery("SELECT id, guest_echo(payload), label FROM sample ORDER BY id")) {
        for (int id = 0; id < SIZES.length; ++id) {
          if (!rows.next() || rows.getInt(1) != id
              || !Arrays.equals(bytes(SIZES[id]), rows.getBytes(2))
              || !("数据-" + id).equals(rows.getString(3))) throw new AssertionError(id);
        }
        if (rows.next() || echo.calls != SIZES.length) throw new AssertionError(echo.calls);
      }
      db.commit();
    } finally {
      Function.destroy(db, "guest_echo");
    }
  }

  public static void verify() throws Exception {
    ClassLoader owner = SqliteProbe.class.getClassLoader();
    Class<?> jdbc = Class.forName("org.sqlite.JDBC", true, owner);
    try {
      if (jdbc.getClassLoader() != owner) throw new AssertionError("Parent JDBC driver");
      try (Connection db = DriverManager.getConnection("jdbc:sqlite::memory:")) {
        if (db.getClass().getClassLoader() != owner) throw new AssertionError("Wrong JDBC driver");
        exercise(db);
      }
    } finally {
      Enumeration<Driver> drivers = DriverManager.getDrivers();
      while (drivers.hasMoreElements()) {
        Driver driver = drivers.nextElement();
        if (driver.getClass().getClassLoader() == owner) DriverManager.deregisterDriver(driver);
      }
    }
    System.out.println("SQLite JNI passed rows=" + SIZES.length + " callback_gc=true rollback=true");
  }
}
