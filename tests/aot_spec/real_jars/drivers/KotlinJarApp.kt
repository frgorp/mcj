package ktjar

enum class Level(val weight: Int) {
    LOW(1),
    MID(2),
    HIGH(3);
}

data class Item(val name: String, val score: Int) {
    fun doubled(): Int = score * 2
}

object Scoring {
    fun tag(bucket: Int): String = when (bucket) {
        1 -> "low"
        2 -> "mid"
        else -> "high"
    }
}

fun main() {
    var sum = 0
    for (i in 1..10) {
        sum += i
    }
    val item = Item("alpha", sum)
    val maybe: String? = null
    val fallback = maybe ?: "default"
    val t = Scoring.tag(3)
    val w = Level.HIGH.weight
    println("KT_JAR:${item.toString()}:${item.doubled()}:${t}:${w}:${fallback}")
}
