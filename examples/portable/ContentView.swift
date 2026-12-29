import MathCore
import SwiftUI

struct ContentView: View {
    @State private var left = "20"
    @State private var right = "22"

    private var result: String {
        guard let a = Int32(left), let b = Int32(right) else {
            return "Введите два целых числа Int32"
        }
        do {
            return String(try add(a, b))
        } catch let error as SyntrelError where error.code == MathCore_OVERFLOW {
            return "Сумма выходит за пределы Int32"
        } catch {
            return "Ошибка вычисления"
        }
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
