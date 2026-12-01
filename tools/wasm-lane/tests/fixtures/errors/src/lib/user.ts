export interface User {
  id: number;
  name: string;
  email?: string;
}

export function makeUser(id: number, name: string): User {
  return { id, name, email: undefined };
}

export function greet(user: User) {
  return "Hello, " + user.nmae;
}
