import { clamp, mean } from "./lib/math";
import { makeUser, type User } from "./lib/user";
import { missing } from "./lib/nowhere";

const level: string = clamp(5, 0, 10);
const users: User[] = [makeUser(1, "a"), makeUser("2", "b")];
const average = mean(users.map((u) => u.id), 3);

function implicit(x) {
  return x * 2;
}

export { level, average, implicit, missing };
