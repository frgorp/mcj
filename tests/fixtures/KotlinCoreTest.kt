package ktest

data class Point(val x: Int, val y: Int) {
    fun sum(): Int = x + y
}

object MathUtil {
    fun fib(n: Int): Int {
        if (n <= 1) return n
        return fib(n - 1) + fib(n - 2)
    }
}

enum class Level(val weight: Int) {
    LOW(1),
    MID(2),
    HIGH(3);
}

fun describe(k: Int): String = when (k) {
    1 -> "one"
    2 -> "two"
    else -> "other"
}

fun main() {
    val p = Point(10, 32)
    var rangeSum = 0
    for (i in 1..5) {
        rangeSum += i
    }
    val f10 = MathUtil.fib(10)
    val nullable: String? = null
    val fallback = nullable ?: "ok"
    val d = describe(2)
    val w = Level.HIGH.weight
    val msg = "KT_OK:${p.sum()}:$rangeSum:$f10:$fallback:$d:$w:${p.toString()}"
    if (msg != "KT_OK:42:15:55:ok:two:3:Point(x=10, y=32)") {
        throw RuntimeException("Unexpected Kotlin output: $msg")
    }
    println(msg)
}
