import MathCore
import SwiftUI

struct ContentView: View {
    @State private var left = "20"
    @State private var right = "22"

    private var result: String {
        guard let a = Int32(left), let b = Int32(right) else {
            return "Введите два целых числа Int32"
        }
        let sum = MathCore_evaluate(a, b)
        if sum.status == MathCore_OK { return String(sum.value) }
        if sum.status == MathCore_OVERFLOW { return "Сумма выходит за пределы Int32" }
        return "Ошибка вычисления"
    }

    var body: some View {
        NavigationView {
            Form {
                Section("Слагаемые") {
                    TextField("Первое число", text: $left)
                    TextField("Второе число", text: $right)
                }
                Section("Сумма") {
                    Text(result).font(.title.monospacedDigit())
                }
            }
            .navigationTitle("Syntrel")
        }
        .navigationViewStyle(.stack)
    }
}
