package org.syntrel.demo

import android.app.Activity
import android.os.Bundle
import android.text.InputType
import android.widget.*
import java.nio.ByteBuffer
import java.nio.ByteOrder.LITTLE_ENDIAN
import org.syntrel.MathCore

class MainActivity : Activity() {
    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val pad = (32 * resources.displayMetrics.density).toInt()
            setPadding(pad, pad * 2, pad, pad)
        }
        fun field(value: String) = EditText(this).apply {
            inputType = InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_FLAG_SIGNED
            setText(value)
            column.addView(this)
        }
        val left = field("20")
        val right = field("22")
        val result = TextView(this).apply { textSize = 24f }
        fun calculate() {
            val x = left.text.toString().toIntOrNull()
            val y = right.text.toString().toIntOrNull()
            result.text = if (x == null || y == null) "Enter two Int32 values" else add(x, y)
        }
        column.addView(Button(this).apply {
            text = "Add with Syntrel"
            setOnClickListener { calculate() }
        })
        column.addView(result)
        setContentView(column)
        calculate()
    }

    private fun add(x: Int, y: Int): String {
        val input = ByteBuffer.allocate(8).order(LITTLE_ENDIAN).putInt(x).putInt(y).array()
        val output = ByteArray(4)
        return when (val status = MathCore.call(input, output)) {
            MathCore.OK -> ByteBuffer.wrap(output).order(LITTLE_ENDIAN).int.toString()
            MathCore.OVERFLOW -> "Int32 overflow"
            else -> "Syntrel error $status"
        }
    }
}
